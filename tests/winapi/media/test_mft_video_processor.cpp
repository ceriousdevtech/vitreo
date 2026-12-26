// The Video Processor MFT (CLSID_VideoProcessorMFT) in system memory, replayed
// against tests/oracle_data/mf_m5_converter_probe{64,32}.expected "== VP identity
// / types / conversions / controls / streaming / frame rate", driven as
// tools/oracle_probe/mf_m5_converter_probe.c does (mft_video_conv_driver.hpp).
// Pictures are checked through the probe's barcode and corner classes and against
// media::convert_image (decision 8).

#include "mft_video_conv_driver.hpp"

#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mft/mft_video_processor.hpp"

namespace vitreo::winapi::mftest {
namespace {

// IMFVideoProcessorControl3 slots (mfidl.h).
enum : u32 {
    kCSetBorderColor = 3, kCSetSourceRectangle, kCSetDestinationRectangle, kCSetMirror, kCSetRotation, kCSetConstrictionSize,
    kCSetRotationOverride, kCEnableHardwareEffects, kCGetSupportedHardwareEffects, kCGetNaturalOutputType,
    kCEnableSphericalVideoProcessing, kCSetSphericalVideoProperties, kCSetOutputDevice,
};

class MfVideoProcessor : public MftVideoConvFixture {
protected:
    GuestAddr make_conv() override {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(MfVideoProcessorMft::create(mgr, marshaler, mft::IID_IMFTransform, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    const char* conv_name() const override { return "VP"; }
    Lines section(const char* s) { return normalized(conv_rec().section(s)); }

    Lines attribute_rows(const std::string& c, GuestAddr attrs) override {
        // transform_attr_rows' keys (mftransform.h / mfapi.h values) and section_identity's five.
        static const std::vector<std::pair<const char*, MfGuid>> keys = {
            {"MF_SA_D3D_AWARE", mft::MF_SA_D3D_AWARE}, {"MF_SA_D3D11_AWARE", mft::MF_SA_D3D11_AWARE},
            {"MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE", mft::MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE},
            {"MF_TRANSFORM_ASYNC", mft::MF_TRANSFORM_ASYNC}, {"MF_TRANSFORM_ASYNC_UNLOCK", mft::MF_TRANSFORM_ASYNC_UNLOCK},
            {"MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER", mft::MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER},
            {"MF_LOW_LATENCY", mft::MF_LOW_LATENCY}, {"MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT", mft::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT},
            {"MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT_PROGRESSIVE", conv_parse_guid("{0f5523a5-1cb2-47c5-a550-2eeb84b4d14a}")},
            {"MFT_CODEC_MERIT_Attribute", mft::MFT_CODEC_MERIT_Attribute},
            {"MF_SA_REQUIRED_SAMPLE_COUNT", conv_parse_guid("{18802c61-324b-4952-abd0-176ff5c696ff}")},
            {"MF_SA_REQUIRED_SAMPLE_COUNT_PROGRESSIVE", conv_parse_guid("{b172d58e-fa77-4e48-8d2a-1df2d850eac2}")},
            {"MFT_DECODER_FINAL_VIDEO_RESOLUTION_HINT", conv_parse_guid("{dc2f8496-15c4-407a-b6f0-1b66ab5fbf53}")},
            {"MF_SA_D3D11_BINDFLAGS", conv_parse_guid("{eacf97ad-065c-4408-bee3-fdcbfd128be2}")},
            {"MF_SA_D3D11_USAGE", conv_parse_guid("{e85fe442-2ca3-486e-a9c7-109dda609880}")},
            {"MFT_ENUM_HARDWARE_URL_Attribute", mft::MFT_ENUM_HARDWARE_URL_Attribute},
            {"MF_VIDEO_MAX_MB_PER_SEC", conv_parse_guid("{e3f2e203-d445-4b8c-9211-ae390d3ba017}")},
            {"{2c0afa19-7a97-4d5a-9ee8-16d4fc518d8c}", conv_parse_guid("{2c0afa19-7a97-4d5a-9ee8-16d4fc518d8c}")},
            {"{04a2cabc-0cab-40b1-a1b9-75bc3658f000}", conv_parse_guid("{04a2cabc-0cab-40b1-a1b9-75bc3658f000}")},
            {"{bdad7bca-0e5f-4b10-ab16-26de381b6293}", conv_parse_guid("{bdad7bca-0e5f-4b10-ab16-26de381b6293}")},
            {"{4a0a1e1f-272c-4fb6-9eb1-db330cbc97ca}", conv_parse_guid("{4a0a1e1f-272c-4fb6-9eb1-db330cbc97ca}")},
            {"{aa4ddb29-5134-4363-ac72-83ec4bc10426}", conv_parse_guid("{aa4ddb29-5134-4363-ac72-83ec4bc10426}")},
        };
        Lines r;
        const auto items = mgr.table().find_as<MfAttributeObject>(attrs)->attrs.items();
        r.push_back(c + " attrs count -> 00000000 " + std::to_string(items.size()));
        for (const auto& it : items) {
            std::string n = vshort(it.key);
            if (it.key == mft::MF_SA_D3D11_AWARE) n = "MF_SA_D3D11_AWARE";
            if (it.key == conv_parse_guid("{093f81b1-4f2e-4631-8168-7934032a01d3}")) n = "MFT_SUPPORT_3DVIDEO";
            r.push_back(c + " attrs " + n + " -> 00000000 " + vvalue_text(items, it.key));
        }
        for (const auto& [n, k] : keys) r.push_back(c + " attr " + n + " -> 00000000 " + vvalue_text(items, k));
        (void)release(MfIface::Attributes, attrs);
        return r;
    }

    GuestAddr control(GuestAddr t) {
        auto [h, c] = qi(MfIface::Transform, t, conv_parse_guid("{2424b3f2-eb23-40f1-91aa-74bddeea0883}"));
        EXPECT_EQ(h, S_OK_HR);
        return c;
    }
    u32 C(GuestAddr c, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::VideoProcessorControl3, c, slot, std::move(args)); }
    GuestAddr rect(i32 l, i32 t, i32 r, i32 b) {
        std::vector<u8> v(16);
        std::memcpy(v.data(), &l, 4);
        std::memcpy(v.data() + 4, &t, 4);
        std::memcpy(v.data() + 8, &r, 4);
        std::memcpy(v.data() + 12, &b, 4);
        return put_bytes(v);
    }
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
    GuestAddr configured(const MfGuid& in, const MfGuid& out, u32 ow, u32 oh) {
        const GuestAddr t = make_conv();
        (void)T(t, kTSetInputType, {0, vtype(in, W, H), 0});
        (void)T(t, kTSetOutputType, {0, vtype(out, ow, oh), 0});
        return t;
    }
    /// frc_case.
    Lines frc_rows(const char* tag, u32 on, u32 od, int disable_frc, bool interlaced) {
        Lines r;
        const std::string pre = std::string("VP ") + tag;
        const GuestAddr t = make_conv();
        if (disable_frc >= 0) {
            const GuestAddr o = out_ptr();
            EXPECT_EQ(T(t, kTGetAttributes, {o}), S_OK_HR);
            const GuestAddr a = static_cast<GuestAddr>(rd_ptr(o));
            mgr.table().find_as<MfAttributeObject>(a)->attrs.set_u32(marshaler, conv_parse_guid("{2c0afa19-7a97-4d5a-9ee8-16d4fc518d8c}"),
                                                                    static_cast<u32>(disable_frc));
            r.push_back(pre + " set MF_XVP_DISABLE_FRC=" + std::to_string(disable_frc) + " -> 00000000");
            (void)release(MfIface::Attributes, a);
        }
        const GuestAddr in = vtype(mft::MFVideoFormat_NV12, W, H);
        if (interlaced) mgr.table().find_as<MfAttributeObject>(in)->attrs.set_u32(marshaler, mfguid::MF_MT_INTERLACE_MODE, 3);
        r.push_back(pre + " SetInputType -> " + hex8(T(t, kTSetInputType, {0, in, 0})));
        r.push_back(pre + " SetOutputType -> " + hex8(T(t, kTSetOutputType, {0, vtype(mft::MFVideoFormat_NV12, W, H, on, od), 0})));
        for (int i = 0; i < 6; ++i) {
            const GuestAddr s = vsample(mft::MFVideoFormat_NV12, W, H, i + 1, static_cast<i64>(i) * 333333, 333333);
            if (interlaced) {
                auto so = mgr.table().find_as<MfSampleObject>(s);
                so->attrs.set_u32(marshaler, mft::MFSampleExtension_Interlaced, 1);
                so->attrs.set_u32(marshaler, mft::MFSampleExtension_BottomFieldFirst, 0);
            }
            r.push_back(fmt("%s in %d -> %08x", pre.c_str(), i, process_input(t, s)));
            (void)release(MfIface::Sample, s);
            vdrain(r, fmt("%s after in %d", pre.c_str(), i), t);
        }
        r.push_back(pre + " COMMAND_DRAIN -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0})));
        vdrain(r, pre + " drain", t);
        (void)release(MfIface::Transform, t);
        return r;
    }
};

TEST_P(MfVideoProcessor, IdentityRowsReplay) {
    const auto want = section("VP identity");
    ASSERT_FALSE(want.empty());
    conv_diff_rows(identity_rows(want), want);
}

TEST_P(MfVideoProcessor, TypeRowsReplay) {
    const auto want = section("VP types");
    std::vector<MfGuid> ins, outs;
    conv_diff_rows(video_types_rows(ins, outs), want);
}

TEST_P(MfVideoProcessor, ConversionRowsReplay) {
    const auto want = section("VP conversions");
    std::vector<MfGuid> ins, outs;
    (void)video_types_rows(ins, outs);
    conv_diff_rows(conversion_rows(ins, outs, true), want);
}

TEST_P(MfVideoProcessor, StreamingRowsReplay) {
    const auto all = section("VP streaming");
    struct Pair {
        const char* in;
        const char* out;
        u32 ow, oh;
        bool aperture;
    };
    for (const Pair& p : {Pair{"NV12", "RGB32", W, H, false}, Pair{"NV12", "RGB32", 352, 288, false}, Pair{"YUY2", "NV12", W, H, false},
                          Pair{"P010", "ARGB32", W, H, true}, Pair{"NV12", "NV12", W, H, false}, Pair{"RGB32", "NV12", W, H, false},
                          Pair{"I420", "YUY2", 88, 72, false}, Pair{"RGB24", "RGB32", W, H, false}}) {
        const std::string pre = fmt("VP %s->%s %ux%u%s ", p.in, p.out, p.ow, p.oh, p.aperture ? " aperture" : "");
        Lines want;
        for (const auto& l : all)
            if (l.rfind(pre, 0) == 0) want.push_back(l);
        ASSERT_FALSE(want.empty()) << pre;
        conv_diff_rows(stream_pair_rows(vsub(p.in), vsub(p.out), p.ow, p.oh, p.aperture), want, pre);
    }
}

TEST_P(MfVideoProcessor, ControlRowsReplay) {
    const auto want = section("VP controls");
    Lines got;
    int frame_no = 0;
    const GuestAddr t = configured(mft::MFVideoFormat_NV12, mft::MFVideoFormat_RGB32, W, H);
    for (const char* n : {"", "2", "3"}) {
        const MfGuid iid = std::string(n).empty() ? conv_parse_guid("{a3f675d5-6119-4f7f-a100-1d8b280f0efb}")
                           : std::string(n) == "2" ? conv_parse_guid("{bde633d3-e1dc-4a7f-a693-bbae399c4a20}")
                                                   : conv_parse_guid("{2424b3f2-eb23-40f1-91aa-74bddeea0883}");
        auto [h, p] = qi(MfIface::Transform, t, iid);
        got.push_back(std::string("VP QI IMFVideoProcessorControl") + n + " -> " + hex8(h));
        if (h == S_OK_HR) (void)mgr.table().release(marshaler, p);
    }
    const GuestAddr c = control(t);
    one_frame(got, "VP baseline", t, frame_no);
    got.push_back("VP SetBorderColor(NULL) -> " + hex8(C(c, kCSetBorderColor, {0})));
    got.push_back("VP SetBorderColor(red) -> " + hex8(C(c, kCSetBorderColor, {put_bytes({0, 0, 255, 255})})));
    got.push_back("VP SetSourceRectangle(NULL) -> " + hex8(C(c, kCSetSourceRectangle, {0})));
    got.push_back("VP SetSourceRectangle(1,0,175,144) -> " + hex8(C(c, kCSetSourceRectangle, {rect(1, 0, 175, 144)})));
    one_frame(got, "VP source 1,0,175,144", t, frame_no);
    got.push_back("VP SetSourceRectangle(0,0,88,72) -> " + hex8(C(c, kCSetSourceRectangle, {rect(0, 0, 88, 72)})));
    one_frame(got, "VP source 0,0,88,72", t, frame_no);
    got.push_back("VP SetSourceRectangle(-10,-10,500,500) -> " + hex8(C(c, kCSetSourceRectangle, {rect(-10, -10, 500, 500)})));
    one_frame(got, "VP source out of range", t, frame_no);
    got.push_back("VP SetSourceRectangle(inverted) -> " + hex8(C(c, kCSetSourceRectangle, {rect(100, 100, 50, 50)})));
    one_frame(got, "VP source inverted", t, frame_no);
    got.push_back("VP SetSourceRectangle(full) -> " + hex8(C(c, kCSetSourceRectangle, {rect(0, 0, W, H)})));
    got.push_back("VP SetDestinationRectangle(NULL) -> " + hex8(C(c, kCSetDestinationRectangle, {0})));
    got.push_back("VP SetDestinationRectangle(0,72,176,144) -> " + hex8(C(c, kCSetDestinationRectangle, {rect(0, 72, W, H)})));
    one_frame(got, "VP destination bottom half", t, frame_no);
    got.push_back("VP SetDestinationRectangle(full) -> " + hex8(C(c, kCSetDestinationRectangle, {rect(0, 0, W, H)})));
    got.push_back("VP SetMirror(MIRROR_HORIZONTAL) -> " + hex8(C(c, kCSetMirror, {1})));
    one_frame(got, "VP mirror horizontal", t, frame_no);
    got.push_back("VP SetMirror(MIRROR_VERTICAL) -> " + hex8(C(c, kCSetMirror, {2})));
    one_frame(got, "VP mirror vertical", t, frame_no);
    got.push_back("VP SetMirror(7) -> " + hex8(C(c, kCSetMirror, {7})));
    got.push_back("VP SetMirror(MIRROR_NONE) -> " + hex8(C(c, kCSetMirror, {0})));
    got.push_back("VP SetRotation(ROTATION_NORMAL) -> " + hex8(C(c, kCSetRotation, {1})));
    got.push_back("VP SetRotation(5) -> " + hex8(C(c, kCSetRotation, {5})));
    got.push_back("VP SetRotation(ROTATION_NONE) -> " + hex8(C(c, kCSetRotation, {0})));
    got.push_back("VP SetConstrictionSize(NULL) -> " + hex8(C(c, kCSetConstrictionSize, {0})));
    {
        std::vector<u8> sz(8);
        const i32 cx = 88, cy = 72;
        std::memcpy(sz.data(), &cx, 4);
        std::memcpy(sz.data() + 4, &cy, 4);
        got.push_back("VP SetConstrictionSize(88x72) -> " + hex8(C(c, kCSetConstrictionSize, {put_bytes(sz)})));
        one_frame(got, "VP constriction 88x72", t, frame_no);
        got.push_back("VP SetConstrictionSize(0x0) -> " + hex8(C(c, kCSetConstrictionSize, {put_bytes(std::vector<u8>(8, 0))})));
    }
    got.push_back("VP SetRotationOverride(90) -> " + hex8(C(c, kCSetRotationOverride, {90})));
    {
        const auto cur = cur_type(t, false);
        const u64 fs = cur ? mfconv::get_u64(*cur, mfguid::MF_MT_FRAME_SIZE).value_or(0) : 0;
        got.push_back(fmt("VP rotation override 90 GetOutputCurrentType -> %08x %ux%u", cur ? 0u : 0xC00D6D60u,
                          static_cast<u32>(fs >> 32), static_cast<u32>(fs)));
    }
    one_frame(got, "VP rotation override 90", t, frame_no);
    got.push_back("VP SetRotationOverride(45) -> " + hex8(C(c, kCSetRotationOverride, {45})));
    got.push_back("VP SetRotationOverride(0) -> " + hex8(C(c, kCSetRotationOverride, {0})));
    got.push_back("VP EnableHardwareEffects(TRUE) -> " + hex8(C(c, kCEnableHardwareEffects, {1})));
    got.push_back("VP EnableHardwareEffects(FALSE) -> " + hex8(C(c, kCEnableHardwareEffects, {0})));
    {
        const GuestAddr fx = alloc(4);
        EXPECT_TRUE(memory.write_u32(fx, 0xCCCC).is_ok());
        const u32 h = C(c, kCGetSupportedHardwareEffects, {fx});
        got.push_back(fmt("VP GetSupportedHardwareEffects -> %08x 0x%x", h, rd32(fx)));
        got.push_back("VP GetSupportedHardwareEffects(NULL) -> " + hex8(C(c, kCGetSupportedHardwareEffects, {0})));
    }
    {
        const GuestAddr o = out_ptr();
        const u32 h = C(c, kCGetNaturalOutputType, {o});
        const GuestAddr nt = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
        mfconv::Items items;
        if (nt) items = enumerated(nt);
        const u64 fs = mfconv::get_u64(items, mfguid::MF_MT_FRAME_SIZE).value_or(0);
        got.push_back(fmt("VP GetNaturalOutputType -> %08x %s %ux%u", h,
                          nt ? vshort(mfconv::get_guid(items, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{})).c_str() : "-",
                          static_cast<u32>(fs >> 32), static_cast<u32>(fs)));
        if (nt) {
            Lines d = vdump("VP natural output type", items);
            for (auto& l : d) {
                // mf_probe_common.h names MF_MT_VIDEO_3D.
                const std::string k3d = vshort(conv_parse_guid("{cb5e88cf-7b5b-476b-85aa-1ca5ae187555}"));
                if (const usize at = l.find(k3d); at != std::string::npos) l.replace(at, k3d.size(), "MF_MT_VIDEO_3D");
            }
            append(got, d);
            (void)release(MfIface::MediaType, nt);
        }
        // Windows faults here ("GetNaturalOutputType(NULL): exception c0000005"); Vitreo: E_POINTER.
        EXPECT_EQ(C(c, kCGetNaturalOutputType, {0}), E_POINTER_HR);
        got.push_back("VP GetNaturalOutputType(NULL): exception c0000005");
    }
    got.push_back("VP EnableSphericalVideoProcessing(TRUE, Equirectangular, Flat) -> " + hex8(C(c, kCEnableSphericalVideoProcessing, {1, 1, 0})));
    {
        // Five FLOATs by value: 0, 0, 0, 1, 90.
        auto fbits = [](float f) {
            u32 v;
            std::memcpy(&v, &f, 4);
            return static_cast<u64>(v);
        };
        got.push_back("VP SetSphericalVideoProperties(0,0,0,1,90) -> " +
                      hex8(C(c, kCSetSphericalVideoProperties, {fbits(0), fbits(0), fbits(0), fbits(1), fbits(90)})));
    }
    got.push_back("VP EnableSphericalVideoProcessing(FALSE) -> " + hex8(C(c, kCEnableSphericalVideoProcessing, {0, 0, 1})));
    got.push_back("VP SetOutputDevice(NULL) -> " + hex8(C(c, kCSetOutputDevice, {0})));
    (void)mgr.table().release(marshaler, c);
    (void)release(MfIface::Transform, t);
    {
        const GuestAddr r = make_conv();
        const GuestAddr in = vtype(mft::MFVideoFormat_NV12, W, H);
        mgr.table().find_as<MfAttributeObject>(in)->attrs.set_u32(marshaler, mft::MF_MT_VIDEO_ROTATION, 90);
        got.push_back("VP rotated input SetInputType(MF_MT_VIDEO_ROTATION 90) -> " + hex8(T(r, kTSetInputType, {0, in, 0})));
        got.push_back("VP rotated input SetOutputType(144x176) -> " + hex8(T(r, kTSetOutputType, {0, vtype(mft::MFVideoFormat_RGB32, H, W), 0})));
        const GuestAddr rc = control(r);
        got.push_back("VP rotated input SetRotation(ROTATION_NORMAL) -> " + hex8(C(rc, kCSetRotation, {1})));
        one_frame(got, "VP rotated input NORMAL", r, frame_no);
        got.push_back("VP rotated input SetRotation(ROTATION_NONE) -> " + hex8(C(rc, kCSetRotation, {0})));
        one_frame(got, "VP rotated input NONE", r, frame_no);
        (void)mgr.table().release(marshaler, rc);
        (void)release(MfIface::Transform, r);
    }
    {
        const GuestAddr r = make_conv();
        const GuestAddr in = vtype(mft::MFVideoFormat_NV12, W, H);
        mgr.table().find_as<MfAttributeObject>(in)->attrs.set_u64(marshaler, mfguid::MF_MT_PIXEL_ASPECT_RATIO, (2ull << 32) | 1);
        got.push_back("VP PAR 2:1 SetInputType -> " + hex8(T(r, kTSetInputType, {0, in, 0})));
        got.push_back("VP PAR 2:1 SetOutputType -> " + hex8(T(r, kTSetOutputType, {0, vtype(mft::MFVideoFormat_RGB32, W, H), 0})));
        one_frame(got, "VP PAR 2:1", r, frame_no);
        (void)release(MfIface::Transform, r);
    }
    conv_diff_rows(got, want);
}

TEST_P(MfVideoProcessor, FrameRateRowsReplay) {
    const auto want = section("VP frame rate");
    Lines got;
    append(got, frc_rows("30->60", 60, 1, -1, false));
    append(got, frc_rows("30->60 DISABLE_FRC=0", 60, 1, 0, false));
    append(got, frc_rows("30->60 DISABLE_FRC=1", 60, 1, 1, false));
    append(got, frc_rows("30->15", 15, 1, -1, false));
    append(got, frc_rows("30->15 DISABLE_FRC=1", 15, 1, 1, false));
    append(got, frc_rows("30->24", 24, 1, -1, false));
    append(got, frc_rows("30->23.976", 24000, 1001, -1, false));
    append(got, frc_rows("interlaced 30->30", 30, 1, -1, true));
    append(got, frc_rows("interlaced 30->60", 60, 1, -1, true));
    append(got, frc_rows("interlaced 30->60 DISABLE_FRC=1", 60, 1, 1, true));
    conv_diff_rows(got, want);
}

TEST_P(MfVideoProcessor, ScaledOutputMatchesPortableScale) {
    // NV12 176x144 -> RGB32 352x288 (same aspect, no border): the MFT's
    // picture is media::convert_image's with the same rectangles.
    const GuestAddr t = configured(mft::MFVideoFormat_NV12, mft::MFVideoFormat_RGB32, 352, 288);
    std::vector<u8> in(W * H * 3 / 2);
    u32 seed = 3;
    for (auto& b : in) b = static_cast<u8>(16 + ((seed = seed * 1103515245 + 12345) >> 16) % 220);
    const GuestAddr s = new_sample();
    add_buffer(s, mem_buffer(in.data(), in.size()));
    set_time(s, 0);
    ASSERT_EQ(process_input(t, s), S_OK_HR);
    (void)release(MfIface::Sample, s);
    const GuestAddr o = new_sample();
    add_buffer(o, mem_buffer(nullptr, 0, 352 * 288 * 4));
    ASSERT_EQ(process_output(t, o).first, S_OK_HR);
    auto so = mgr.table().find_as<MfSampleObject>(o);
    auto b = mgr.table().find_as<MfBufferObject>(so->buffers()[0]);
    GuestAddr data = 0;
    ASSERT_EQ(b->lock(marshaler, data), S_OK_HR);
    const auto got = read_bytes(data, b->current_length());
    (void)b->unlock(marshaler);
    std::vector<u8> want(352 * 288 * 4);
    vitreo::media::PixelImage src, dst;
    ASSERT_TRUE(vitreo::media::pixel_layout(vitreo::media::PixelFormat::NV12, W, H, W, in.data(), src, nullptr));
    ASSERT_TRUE(vitreo::media::pixel_layout(vitreo::media::PixelFormat::RGB32, 352, 288, 352 * 4, want.data(), dst, nullptr));
    ASSERT_TRUE(vitreo::media::convert_image(src, dst, vitreo::media::ConvertParams{}));
    ASSERT_EQ(got.size(), want.size());
    int worst = 0;
    for (usize i = 0; i < got.size(); ++i) worst = std::max(worst, std::abs(got[i] - want[i]));
    EXPECT_LE(worst, 1);
    (void)release(MfIface::Sample, o);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfVideoProcessor, RegisteredUnderItsClsid) {
    register_builtin_converters(mgr);
    const GuestAddr out = out_ptr();
    const auto f = mgr.transforms().host_class(mft::CLSID_VideoProcessorMFT);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ((*f)(marshaler, mft::IID_IMFTransform, out), S_OK_HR);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(t, 0u);
    EXPECT_TRUE(mgr.table().find_as<MfVideoProcessorMft>(t) != nullptr);
    (void)release(MfIface::Transform, t);
}

INSTANTIATE_TEST_SUITE_P(, MfVideoProcessor, ::testing::Bool(), bits_name);

}  // namespace
}  // namespace vitreo::winapi::mftest
