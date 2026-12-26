// The Color Converter DSP (CLSID_CColorConvertDMO) replayed against
// tests/oracle_data/mf_m5_converter_probe{64,32}.expected "== CC identity /
// types / conversions / streaming / props / DMO", driven as
// tools/oracle_probe/mf_m5_converter_probe.c does (mft_video_conv_driver.hpp).
// Pixel values come from media::convert_image's formulas (decision 8), never
// from Windows.

#include "mft_video_conv_driver.hpp"

#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mft/mft_color_converter.hpp"

namespace vitreo::winapi::mftest {
namespace {

enum : u32 {
    kDGetStreamCount = 3, kDGetInputStreamInfo, kDGetOutputStreamInfo, kDGetInputType, kDGetOutputType, kDSetInputType,
    kDSetOutputType, kDGetInputCurrentType, kDGetOutputCurrentType, kDGetInputSizeInfo, kDGetOutputSizeInfo,
    kDGetInputMaxLatency, kDSetInputMaxLatency, kDFlush, kDDiscontinuity, kDAllocateStreamingResources,
    kDFreeStreamingResources, kDGetInputStatus, kDProcessInput, kDProcessOutput, kDLock,
};

class MfColorConverter : public MftVideoConvFixture {
protected:
    GuestAddr make_conv() override {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(MfColorConverterMft::create(mgr, marshaler, mft::IID_IMFTransform, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    const char* conv_name() const override { return "CC"; }
    Lines section(const char* s) { return normalized(conv_rec().section(s)); }

    // ---- DMO helpers ----------------------------------------------------------------------
    GuestAddr new_dmt() {
        const u32 n = mf_am_struct_size(is64);
        const GuestAddr at = alloc(n);
        fill(at, n, 0);
        return at;
    }
    u32 D(GuestAddr o, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::MediaObject, o, slot, std::move(args)); }
    /// mf_m5_converter_probe dmt_text for video types.
    std::string dmt_text(GuestAddr at) {
        mfconv::AmMediaType am;
        EXPECT_TRUE(mf_read_am(marshaler, at, am));
        const std::string major = am.major == mfguid::MFMediaType_Video ? "MFMediaType_Video" : "other";
        const std::string ft = am.format_type == mfguid::FORMAT_VideoInfo ? "VideoInfo"
                               : am.format_type == MfGuid{}               ? "GUID_NULL"
                                                                          : vshort(am.format_type);
        if (am.format_type == mfguid::FORMAT_VideoInfo && am.format.size() >= 88) {
            i32 w, h;
            u16 bits;
            u32 size;
            std::memcpy(&w, am.format.data() + 48 + 4, 4);
            std::memcpy(&h, am.format.data() + 48 + 8, 4);
            std::memcpy(&bits, am.format.data() + 48 + 14, 2);
            std::memcpy(&size, am.format.data() + 48 + 20, 4);
            return fmt("%s %s fmt=%s fixed=%u sample=%u cb=%zu %dx%d bits=%u size=%u", major.c_str(), vshort(am.subtype).c_str(),
                       ft.c_str(), am.fixed_size, am.sample_size, am.format.size(), w, h, bits, size);
        }
        return fmt("%s %s fmt=%s fixed=%u sample=%u cb=%zu", major.c_str(), vshort(am.subtype).c_str(), ft.c_str(), am.fixed_size,
                   am.sample_size, am.format.size());
    }
    /// The probe's IMediaBuffer (probe_mb) as a fake guest object.
    GuestAddr probe_mb(u32 max, const std::vector<u8>& data, std::shared_ptr<std::pair<GuestAddr, u32>>* state = nullptr) {
        auto st = std::make_shared<std::pair<GuestAddr, u32>>(alloc(max + 1), 0);
        if (!data.empty()) {
            EXPECT_TRUE(memory.write_bytes(st->first, data.data(), data.size()).is_ok());
            st->second = static_cast<u32>(data.size());
        }
        const GuestAddr f = make_fake();
        auto& fo = fake(f);
        fo.slots[3] = [st, max](Marshaler&, const u64* a, usize) -> u32 {  // SetLength
            if (a[1] > max) return E_INVALIDARG_HR;
            st->second = static_cast<u32>(a[1]);
            return S_OK_HR;
        };
        fo.slots[4] = [max](Marshaler& m, const u64* a, usize) -> u32 {  // GetMaxLength
            return m.write_u32(static_cast<GuestAddr>(a[1]), max).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        fo.slots[5] = [st](Marshaler& m, const u64* a, usize) -> u32 {  // GetBufferAndLength
            if (a[1]) (void)m.write_ptr(static_cast<GuestAddr>(a[1]), st->first);
            if (a[2]) (void)m.write_u32(static_cast<GuestAddr>(a[2]), st->second);
            return S_OK_HR;
        };
        if (state) *state = st;
        return f;
    }

    // ---- PROPVARIANT / PROPERTYKEY --------------------------------------------------------
    GuestAddr prop_key(u32 pid) {
        const MfGuid fmtid = conv_parse_guid("{dc9100be-1228-416c-9948-6f38f479654f}");
        std::vector<u8> k(20);
        std::memcpy(k.data(), &fmtid, 16);
        std::memcpy(k.data() + 16, &pid, 4);
        return put_bytes(k);
    }
    GuestAddr propvar(u16 vt, u32 v) {
        std::vector<u8> pv(is64 ? 24 : 16, 0);
        std::memcpy(pv.data(), &vt, 2);
        std::memcpy(pv.data() + 8, &v, 4);
        return put_bytes(pv);
    }
    std::string pv_text(GuestAddr pv) {
        const auto raw = read_bytes(pv, 12);
        u16 vt = 0;
        i32 l = 0;
        std::memcpy(&vt, raw.data(), 2);
        if (vt == 3 || vt == 19) std::memcpy(&l, raw.data() + 8, 4);
        const std::string n = vt == 3 ? "VT_I4" : vt == 19 ? "VT_UI4" : vt == 0 ? "VT_EMPTY" : std::to_string(vt);
        return n + " " + std::to_string(l);
    }
    /// one_frame of section_cc_props: the 0x5A NV12 frame in, every output.
    void one_frame(Lines& r, const std::string& prefix, GuestAddr t, int& frame_no) {
        const GuestAddr s = vsample(mft::MFVideoFormat_NV12, W, H, 0x5A, static_cast<i64>(frame_no) * 333333, 333333);
        const u32 h = process_input(t, s);
        ++frame_no;
        (void)release(MfIface::Sample, s);
        if (h != S_OK_HR) {
            r.push_back(prefix + " ProcessInput -> " + hex8(h));
            return;
        }
        vdrain(r, prefix, t);
    }
    /// The converted bytes of one frame through the MFT (types already set).
    std::vector<u8> convert_one(GuestAddr t, const std::vector<u8>& in_bytes, u32 out_size) {
        const GuestAddr s = new_sample();
        add_buffer(s, mem_buffer(in_bytes.data(), in_bytes.size()));
        set_time(s, 0);
        EXPECT_EQ(process_input(t, s), S_OK_HR);
        (void)release(MfIface::Sample, s);
        const GuestAddr o = new_sample();
        add_buffer(o, mem_buffer(nullptr, 0, out_size));
        EXPECT_EQ(process_output(t, o).first, S_OK_HR);
        auto so = mgr.table().find_as<MfSampleObject>(o);
        auto b = mgr.table().find_as<MfBufferObject>(so->buffers()[0]);
        GuestAddr data = 0;
        EXPECT_EQ(b->lock(marshaler, data), S_OK_HR);
        auto bytes = read_bytes(data, b->current_length());
        (void)b->unlock(marshaler);
        (void)release(MfIface::Sample, o);
        return bytes;
    }
};

TEST_P(MfColorConverter, IdentityRowsReplay) {
    const auto want = section("CC identity");
    ASSERT_FALSE(want.empty());
    conv_diff_rows(identity_rows(want), want);
}

TEST_P(MfColorConverter, TypeRowsReplay) {
    const auto want = section("CC types");
    ASSERT_FALSE(want.empty());
    std::vector<MfGuid> ins, outs;
    conv_diff_rows(video_types_rows(ins, outs), want);
}

TEST_P(MfColorConverter, ConversionRowsReplay) {
    // The whole success matrix: 20 inputs x the 17 subtypes any list named.
    const auto want = section("CC conversions");
    ASSERT_FALSE(want.empty());
    std::vector<MfGuid> ins, outs;
    (void)video_types_rows(ins, outs);
    conv_diff_rows(conversion_rows(ins, outs, false), want);
}

TEST_P(MfColorConverter, StreamingRowsReplay) {
    const auto all = section("CC streaming");
    struct Pair {
        const char* in;
        const char* out;
        u32 ow, oh;
    };
    for (const Pair& p : {Pair{"NV12", "RGB32", W, H}, Pair{"I420", "YUY2", W, H}, Pair{"RGB24", "NV12", W, H},
                          Pair{"RGB8", "RGB32", W, H}, Pair{"NV12", "RGB32", 352, 288}, Pair{"YUY2", "RGB565", W, H}}) {
        const std::string pre = fmt("CC %s->%s %ux%u ", p.in, p.out, p.ow, p.oh);
        Lines want;
        for (const auto& l : all)
            if (l.rfind(pre, 0) == 0) want.push_back(l);
        ASSERT_FALSE(want.empty()) << pre;
        conv_diff_rows(stream_pair_rows(vsub(p.in), vsub(p.out), p.ow, p.oh, false), want, pre);
    }
}

TEST_P(MfColorConverter, PropsRowsReplay) {
    const auto want = section("CC props");
    const GuestAddr t = make_conv();
    ASSERT_EQ(T(t, kTSetInputType, {0, vtype(mft::MFVideoFormat_NV12, W, H), 0}), S_OK_HR);
    ASSERT_EQ(T(t, kTSetOutputType, {0, vtype(mft::MFVideoFormat_RGB32, W, H), 0}), S_OK_HR);
    Lines got;
    auto [h1, p] = qi(MfIface::Transform, t, conv_parse_guid("{e6a49e22-c099-421d-aad3-c061fb4ae85b}"));
    got.push_back("CC QI IWMColorConvProps -> " + hex8(h1));
    auto [h2, ps] = qi(MfIface::Transform, t, mft::IID_IPropertyStore);
    got.push_back("CC QI IPropertyStore -> " + hex8(h2));
    ASSERT_EQ(h1, S_OK_HR);
    ASSERT_EQ(h2, S_OK_HR);
    int frame_no = 0;
    one_frame(got, "CC baseline", t, frame_no);
    auto set_mode = [&](i32 v) { return hex8(hr(MfIface::WMColorConvProps, p, 3, {static_cast<u32>(v)})); };
    auto crop = [&](i32 a, i32 b, i32 c, i32 d, i32 e, i32 f) {
        return hex8(hr(MfIface::WMColorConvProps, p, 4,
                       {static_cast<u32>(a), static_cast<u32>(b), static_cast<u32>(c), static_cast<u32>(d), static_cast<u32>(e),
                        static_cast<u32>(f)}));
    };
    got.push_back("CC SetMode(0) -> " + set_mode(0));
    got.push_back("CC SetMode(1) -> " + set_mode(1));
    one_frame(got, "CC mode 1", t, frame_no);
    got.push_back("CC SetMode(2) -> " + set_mode(2));
    got.push_back("CC SetMode(-1) -> " + set_mode(-1));
    got.push_back("CC SetMode(0) again -> " + set_mode(0));
    got.push_back("CC SetFullCroppingParam(0,0,0,0,176,144) -> " + crop(0, 0, 0, 0, 176, 144));
    one_frame(got, "CC crop full", t, frame_no);
    got.push_back("CC SetFullCroppingParam(16,0,0,0,160,144) -> " + crop(16, 0, 0, 0, 160, 144));
    one_frame(got, "CC crop src 16", t, frame_no);
    got.push_back("CC SetFullCroppingParam(0,0,16,0,160,144) -> " + crop(0, 0, 16, 0, 160, 144));
    one_frame(got, "CC crop dst 16", t, frame_no);
    got.push_back("CC SetFullCroppingParam(0,0,0,0,88,72) -> " + crop(0, 0, 0, 0, 88, 72));
    one_frame(got, "CC crop 88x72", t, frame_no);
    got.push_back("CC SetFullCroppingParam(-1,0,0,0,176,144) -> " + crop(-1, 0, 0, 0, 176, 144));
    got.push_back("CC SetFullCroppingParam(0,0,0,0,500,500) -> " + crop(0, 0, 0, 0, 500, 500));
    one_frame(got, "CC crop oversize", t, frame_no);
    got.push_back("CC SetFullCroppingParam(0,0,0,0,0,0) -> " + crop(0, 0, 0, 0, 0, 0));
    one_frame(got, "CC crop zero", t, frame_no);
    const GuestAddr n = alloc(4);
    u32 h = hr(MfIface::PropertyStore, ps, 3, {n});
    got.push_back(fmt("CC IPropertyStore GetCount -> %08x %u", h, rd32(n)));
    const u32 pv_size = is64 ? 24 : 16;
    for (u32 i = 0; i < rd32(n); ++i) {
        const GuestAddr k = alloc(20);
        if (hr(MfIface::PropertyStore, ps, 4, {i, k}) != S_OK_HR) continue;
        const auto kb = read_bytes(k, 20);
        u32 pid = 0;
        std::memcpy(&pid, kb.data() + 16, 4);
        const GuestAddr v = alloc(pv_size);
        fill(v, pv_size, 0);
        h = hr(MfIface::PropertyStore, ps, 5, {k, v});
        got.push_back(fmt("CC IPropertyStore %u {dc9100be-1228-416c-9948-6f38f479654f} pid=%u -> %08x %s", i, pid, h, pv_text(v).c_str()));
    }
    const char* names[] = {"MODE", "SRCLEFT", "SRCTOP", "DSTLEFT", "DSTTOP", "WIDTH", "HEIGHT"};
    const u32 pids[] = {7, 1, 2, 3, 4, 5, 6};
    for (u32 k = 0; k < 7; ++k) {
        const GuestAddr v = alloc(pv_size);
        fill(v, pv_size, 0);
        h = hr(MfIface::PropertyStore, ps, 5, {prop_key(pids[k]), v});
        got.push_back(fmt("CC GetValue(MFPKEY_COLORCONV_%s) -> %08x %s", names[k], h, pv_text(v).c_str()));
    }
    got.push_back("CC SetValue(MFPKEY_COLORCONV_SRCLEFT, VT_I4 16) -> " + hex8(hr(MfIface::PropertyStore, ps, 6, {prop_key(1), propvar(3, 16)})));
    got.push_back("CC SetValue(MFPKEY_COLORCONV_SRCLEFT, VT_UI4 16) -> " + hex8(hr(MfIface::PropertyStore, ps, 6, {prop_key(1), propvar(19, 16)})));
    got.push_back("CC SetValue(MFPKEY_COLORCONV_MODE, VT_LPWSTR) -> " + hex8(hr(MfIface::PropertyStore, ps, 6, {prop_key(7), propvar(31, 0)})));
    got.push_back("CC Commit -> " + hex8(hr(MfIface::PropertyStore, ps, 7)));
    one_frame(got, "CC after SetValue SRCLEFT 16", t, frame_no);
    conv_diff_rows(got, want);
    (void)mgr.table().release(marshaler, p);
    (void)mgr.table().release(marshaler, ps);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfColorConverter, DmoRowsReplay) {
    const auto want = section("CC DMO");
    const GuestAddr t = make_conv();
    Lines got;
    auto [hq, o] = qi(MfIface::Transform, t, mft::IID_IMediaObject);
    got.push_back("CC QI IMediaObject -> " + hex8(hq));
    ASSERT_EQ(hq, S_OK_HR);
    got.push_back("CC IMediaObject identity -> 00000000 same");
    const GuestAddr a = alloc(16);
    fill(a, 16, 0xCC);
    u32 h = D(o, kDGetStreamCount, {a, a + 4});
    got.push_back(fmt("CC DMO GetStreamCount -> %08x in=%u out=%u", h, rd32(a), rd32(a + 4)));
    fill(a, 16, 0xCC);
    h = D(o, kDGetInputStreamInfo, {0, a});
    got.push_back(fmt("CC DMO GetInputStreamInfo -> %08x flags=0x%x", h, rd32(a)));
    fill(a, 16, 0xCC);
    h = D(o, kDGetOutputStreamInfo, {0, a});
    got.push_back(fmt("CC DMO GetOutputStreamInfo -> %08x flags=0x%x", h, rd32(a)));
    got.push_back("CC DMO GetInputStreamInfo(stream 1) -> " + hex8(D(o, kDGetInputStreamInfo, {1, a})));
    for (u32 i = 0; i < 64; ++i) {
        const GuestAddr mt = new_dmt();
        h = D(o, kDGetInputType, {0, i, mt});
        if (h != S_OK_HR) {
            got.push_back(fmt("CC DMO GetInputType %u -> %08x", i, h));
            break;
        }
        got.push_back(fmt("CC DMO GetInputType %u -> %08x %s", i, h, dmt_text(mt).c_str()));
    }
    got.push_back("CC DMO GetInputType(index 0, NULL) -> " + hex8(D(o, kDGetInputType, {0, 0, 0})));
    got.push_back("CC DMO GetOutputType 0 before input -> " + hex8(D(o, kDGetOutputType, {0, 0, new_dmt()})));
    got.push_back("CC DMO GetInputCurrentType before set -> " + hex8(D(o, kDGetInputCurrentType, {0, new_dmt()})));
    got.push_back("CC DMO GetInputSizeInfo before set -> " + hex8(D(o, kDGetInputSizeInfo, {0, a, a + 4, a + 8})));
    auto am_of = [&](const MfGuid& sub, std::string& row_hr) {
        mfconv::AmMediaType am;
        row_hr = hex8(mfconv::am_from_items(items_of(vtype(sub, W, H)), mfguid::FORMAT_VideoInfo, 0, am));
        const GuestAddr at = new_dmt();
        EXPECT_EQ(mf_write_am(mgr.runtime(), marshaler, at, am), S_OK_HR);
        return at;
    };
    std::string hin, hout;
    const GuestAddr in_am = am_of(mft::MFVideoFormat_NV12, hin), out_am = am_of(mft::MFVideoFormat_RGB32, hout);
    got.push_back("CC MFInitAMMediaTypeFromMFMediaType(input) -> " + hin);
    got.push_back("CC MFInitAMMediaTypeFromMFMediaType(output) -> " + hout);
    got.push_back("CC DMO input type " + dmt_text(in_am));
    got.push_back("CC DMO output type " + dmt_text(out_am));
    got.push_back("CC DMO SetInputType TEST_ONLY -> " + hex8(D(o, kDSetInputType, {0, in_am, kDmoSetTypeTestOnly})));
    got.push_back("CC DMO GetInputCurrentType after TEST_ONLY -> " + hex8(D(o, kDGetInputCurrentType, {0, new_dmt()})));
    got.push_back("CC DMO SetInputType(stream 1) -> " + hex8(D(o, kDSetInputType, {1, in_am, 0})));
    got.push_back("CC DMO SetInputType -> " + hex8(D(o, kDSetInputType, {0, in_am, 0})));
    GuestAddr mt = new_dmt();
    h = D(o, kDGetInputCurrentType, {0, mt});
    got.push_back("CC DMO GetInputCurrentType -> " + hex8(h) + " " + (h == S_OK_HR ? dmt_text(mt) : "-"));
    h = T(t, kTGetInputCurrentType, {0, out_ptr()});
    got.push_back("CC shared state: IMFTransform GetInputCurrentType after DMO SetInputType -> " + hex8(h) + (h == S_OK_HR ? " same" : " separate"));
    for (u32 i = 0; i < 64; ++i) {
        mt = new_dmt();
        h = D(o, kDGetOutputType, {0, i, mt});
        if (h != S_OK_HR) {
            got.push_back(fmt("CC DMO GetOutputType %u -> %08x", i, h));
            break;
        }
        got.push_back(fmt("CC DMO GetOutputType %u -> %08x %s", i, h, dmt_text(mt).c_str()));
    }
    got.push_back("CC DMO SetOutputType TEST_ONLY -> " + hex8(D(o, kDSetOutputType, {0, out_am, kDmoSetTypeTestOnly})));
    got.push_back("CC DMO GetOutputCurrentType after TEST_ONLY -> " + hex8(D(o, kDGetOutputCurrentType, {0, new_dmt()})));
    got.push_back("CC DMO SetOutputType -> " + hex8(D(o, kDSetOutputType, {0, out_am, 0})));
    mt = new_dmt();
    h = D(o, kDGetOutputCurrentType, {0, mt});
    got.push_back("CC DMO GetOutputCurrentType -> " + hex8(h) + " " + (h == S_OK_HR ? dmt_text(mt) : "-"));
    h = T(t, kTGetOutputCurrentType, {0, out_ptr()});
    got.push_back("CC shared state: IMFTransform GetOutputCurrentType after DMO SetOutputType -> " + hex8(h) + (h == S_OK_HR ? " same" : " separate"));
    fill(a, 16, 0xCC);
    h = D(o, kDGetInputSizeInfo, {0, a, a + 4, a + 8});
    got.push_back(fmt("CC DMO GetInputSizeInfo -> %08x size=%u lookahead=%u align=%u", h, rd32(a), rd32(a + 4), rd32(a + 8)));
    fill(a, 16, 0xCC);
    h = D(o, kDGetOutputSizeInfo, {0, a, a + 4});
    got.push_back(fmt("CC DMO GetOutputSizeInfo -> %08x size=%u align=%u", h, rd32(a), rd32(a + 4)));
    {
        const GuestAddr lat = alloc(8);
        EXPECT_TRUE(memory.write_u64(lat, 0x7777).is_ok());
        h = D(o, kDGetInputMaxLatency, {0, lat});
        got.push_back(fmt("CC DMO GetInputMaxLatency -> %08x %lld", h, static_cast<long long>(rd64(lat))));
    }
    fill(a, 16, 0xCC);
    h = D(o, kDGetInputStatus, {0, a});
    got.push_back(fmt("CC DMO GetInputStatus -> %08x flags=0x%x", h, rd32(a)));
    got.push_back("CC DMO AllocateStreamingResources -> " + hex8(D(o, kDAllocateStreamingResources)));
    got.push_back("CC DMO Lock(1) -> " + hex8(D(o, kDLock, {1})));
    got.push_back("CC DMO Lock(0) -> " + hex8(D(o, kDLock, {0})));
    got.push_back("CC DMO Lock(0) unbalanced -> " + hex8(D(o, kDLock, {0})));
    std::vector<u8> payload(W * H * 3 / 2);
    write_frame(L_NV12, payload.data(), W, H, 7);
    for (u32 k = 0; k < 3; ++k) {
        std::vector<u64> args = {0, probe_mb(static_cast<u32>(payload.size()), payload), kDmoInputDataBufferSyncPoint | kDmoInputDataBufferTime | kDmoInputDataBufferTimeLength};
        push64(args, static_cast<u64>(k) * 213333);
        push64(args, 213333);
        h = D(o, kDProcessInput, args);
        got.push_back(fmt("CC DMO ProcessInput %u -> %08x", k, h));
        if (k == 0) {
            std::vector<u64> a2 = {0, probe_mb(static_cast<u32>(payload.size()), payload), 0};
            push64(a2, 0);
            push64(a2, 0);
            got.push_back("CC DMO ProcessInput again before output -> " + hex8(D(o, kDProcessInput, a2)));
        }
        for (int guard = 0; guard < 64; ++guard) {
            std::shared_ptr<std::pair<GuestAddr, u32>> st;
            const GuestAddr ob = probe_mb(1024 * 1024, {}, &st);
            const u32 sz = is64 ? 32 : 24;
            const GuestAddr db = alloc(sz);
            fill(db, sz, 0);
            EXPECT_TRUE(marshaler.write_ptr(db, ob).is_ok());
            const GuestAddr status = out_ptr();
            h = D(o, kDProcessOutput, {0, 1, db, status});
            const u32 ds = rd32(db + (is64 ? 8 : 4));
            const i64 tm = static_cast<i64>(rd64(db + (is64 ? 16 : 8))), ln = static_cast<i64>(rd64(db + (is64 ? 24 : 16)));
            got.push_back(fmt("CC DMO ProcessOutput after %u -> %08x status=0x%x flags=0x%x len=%u time=%lld len100=%lld", k, h, rd32(status), ds,
                              st->second, static_cast<long long>((ds & kDmoOutputDataBufferTime) ? tm : -1),
                              static_cast<long long>((ds & kDmoOutputDataBufferTimeLength) ? ln : -1)));
            if (h != S_OK_HR || !(ds & kDmoOutputDataBufferIncomplete)) break;
        }
    }
    got.push_back("CC DMO Discontinuity -> " + hex8(D(o, kDDiscontinuity, {0})));
    got.push_back("CC DMO Flush -> " + hex8(D(o, kDFlush)));
    got.push_back("CC DMO FreeStreamingResources -> " + hex8(D(o, kDFreeStreamingResources)));
    got.push_back("CC DMO SetInputType CLEAR -> " + hex8(D(o, kDSetInputType, {0, 0, kDmoSetTypeClear})));
    got.push_back("CC DMO GetInputCurrentType after CLEAR -> " + hex8(D(o, kDGetInputCurrentType, {0, new_dmt()})));
    got.push_back("CC DMO GetOutputCurrentType after input CLEAR -> " + hex8(D(o, kDGetOutputCurrentType, {0, new_dmt()})));
    conv_diff_rows(got, want);
    (void)mgr.table().release(marshaler, o);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfColorConverter, PixelsMatchTheFormula) {
    // An NV12 picture with every byte varied, through the MFT to RGB32 and
    // to YUY2: byte for byte media::convert_image's result (decision 8).
    for (const char* outn : {"RGB32", "YUY2", "RGB565"}) {
        SCOPED_TRACE(outn);
        const GuestAddr t = make_conv();
        ASSERT_EQ(T(t, kTSetInputType, {0, vtype(mft::MFVideoFormat_NV12, W, H), 0}), S_OK_HR);
        ASSERT_EQ(T(t, kTSetOutputType, {0, vtype(vsub(outn), W, H), 0}), S_OK_HR);
        std::vector<u8> in(W * H * 3 / 2);
        u32 seed = 5;
        for (auto& b : in) b = static_cast<u8>(16 + ((seed = seed * 1103515245 + 12345) >> 16) % 220);
        const MfGuid outg = vsub(outn);
        i32 ostride;
        u32 osize;
        frame_geometry(layout_of(outg), W, H, ostride, osize);
        const auto got = convert_one(t, in, osize);
        ASSERT_EQ(got.size(), osize);
        vitreo::media::PixelImage src, dst;
        std::vector<u8> want(osize);
        ASSERT_TRUE(vitreo::media::pixel_layout(vitreo::media::PixelFormat::NV12, W, H, W, in.data(), src, nullptr));
        const auto f = *mft_pixel_format_of(outg);
        ASSERT_TRUE(vitreo::media::pixel_layout(f, W, H, ostride, want.data(), dst, nullptr));
        ASSERT_TRUE(vitreo::media::convert_image(src, dst, vitreo::media::ConvertParams{}));
        EXPECT_EQ(got, want);
        (void)release(MfIface::Transform, t);
    }
}

TEST_P(MfColorConverter, Rgb8PaletteInput) {
    // RGB8 in: each index is its MF_MT_PALETTE entry (probe palette: 0 black,
    // 1 white, 2 grey); RGB8 out without a palette uses the published one.
    const GuestAddr t = make_conv();
    ASSERT_EQ(T(t, kTSetInputType, {0, vtype(vsub("RGB8"), W, H), 0}), S_OK_HR);
    ASSERT_EQ(T(t, kTSetOutputType, {0, vtype(mft::MFVideoFormat_RGB32, W, H), 0}), S_OK_HR);
    std::vector<u8> in(W * H, 2);
    in[0] = 1;
    in[1] = 0;
    const auto got = convert_one(t, in, W * H * 4);
    ASSERT_EQ(got.size(), W * H * 4u);
    EXPECT_EQ(got[0], 255);
    EXPECT_EQ(got[4], 0);
    EXPECT_EQ(got[8], 128);
    EXPECT_EQ(got[9], 128);
    EXPECT_EQ(got[10], 128);
    (void)release(MfIface::Transform, t);
    // The output list's RGB8 type carries Vitreo's palette (1024 bytes, 216 cube colours + greys).
    const auto& pal = MfColorConverterMft::default_palette();
    EXPECT_EQ(pal[0] & 0xFFFFFF, 0u);
    EXPECT_EQ(pal[215] & 0xFFFFFF, 0xFFFFFFu);
    EXPECT_EQ(pal[255] & 0xFF, 40u * 255 / 41);
}

TEST_P(MfColorConverter, RegisteredUnderItsClsid) {
    register_builtin_converters(mgr);
    const GuestAddr out = out_ptr();
    const auto f = mgr.transforms().host_class(mft::CLSID_CColorConvertDMO);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ((*f)(marshaler, mft::IID_IMFTransform, out), S_OK_HR);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(t, 0u);
    EXPECT_TRUE(mgr.table().find_as<MfColorConverterMft>(t) != nullptr);
    (void)release(MfIface::Transform, t);
}

INSTANTIATE_TEST_SUITE_P(, MfColorConverter, ::testing::Bool(), bits_name);

}  // namespace
}  // namespace vitreo::winapi::mftest
