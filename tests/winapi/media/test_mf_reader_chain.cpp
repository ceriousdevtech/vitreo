// SPDX-License-Identifier: LGPL-2.1-only
// The Source Reader's decoder chain over a guest-implemented H.264 decoder
// (both ABIs).
//
// Contract sources:
//  - Learn "Source Reader": the reader finds decoders with MFTEnumEx; Learn
//    MFTEnumEx: "If the MFT_ENUM_FLAG_SORTANDFILTER flag is set ... Local: If
//    the MFT_ENUM_FLAG_LOCALMFT flag is set, local MFTs appear first in the
//    list" (the reader's flags are SYNCMFT | LOCALMFT | SORTANDFILTER, Learn's
//    own FindDecoderEx example), so a decoder registered with MFTRegisterLocal
//    for the stream's subtype is the one the reader activates and keeps.
//  - Learn MF_READWRITE_DISABLE_CONVERTERS: "By default, the source reader ...
//    can perform some format conversions on uncompressed audio and video
//    streams. To disable this behavior, set this attribute to TRUE"; recorded
//    mf_reader_probe "DISABLE_CONVERTERS: SetCurrentMediaType(FIRST_VIDEO,
//    RGB32) -> c00d36b4", "(..., NV12) -> 00000000", "DISABLE_CONVERTERS NV12
//    transforms: count=1 [MFT_CATEGORY_VIDEO_DECODER/GUID_NULL]".
//  - Learn "Handling Stream Changes" (MFT): ProcessOutput returns
//    MF_E_TRANSFORM_STREAM_CHANGE with MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE,
//    the client takes the new type from GetOutputAvailableType and sets it;
//    Learn IMFSourceReader::ReadSample: MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED
//    "The current media type has changed for one or more streams. To get the
//    current media type, call the IMFSourceReader::GetCurrentMediaType method."
//
// The fake decoder follows Learn "Basic MFT Processing Model" for a
// synchronous decoder that holds one input: ProcessInput refuses
// (MF_E_NOTACCEPTING) while an output is pending, ProcessOutput answers
// MF_E_TRANSFORM_NEED_MORE_INPUT without one, the client allocates the output
// sample (no PROVIDES_SAMPLES flag), the output keeps the input's time and
// duration and holds a fill byte that names the decoder.
#include "mf_reader_harness.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"
#include "winapi/media/mft/mft_constants.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

using mfsrc::kMfENoMoreTypes;
using mfsrc::kMfENotAccepting;
using mfsrc::kMfETransformNeedMoreInput;
using mfsrc::kMfETransformStreamChange;
using mfsrc::kMfETransformTypeNotSet;

constexpr u8 kFill = 0x5A;  // the fake decoder's output bytes

class MfReaderChain : public MfReaderFixture {
protected:
    struct Dec {
        GuestAddr obj{0};
        u32 w{0}, h{0};
        u32 change_w{0}, change_h{0};  // a stream change to this size before the first output
        bool changed{false};
        bool in_set{false}, out_set{false};
        MfAttributeStore::Item rate;   // MF_MT_FRAME_RATE of the input type
        bool pending{false};
        i64 in_time{0}, in_dur{0};
        std::vector<i64> in_times;     // every input's time, in decode order
        u32 set_input{0}, set_output{0}, available{0}, inputs{0}, outputs{0}, changes{0};
    };

    void SetUp() override {
        MfReaderFixture::SetUp();
        h264_info = put_bytes(mft_types_to_blob({{mfguid::MFMediaType_Video, mft::MFVideoFormat_H264}}));
        nv12_info = put_bytes(mft_types_to_blob({{mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12}}));
    }
    void TearDown() override {
        for (GuestAddr r : readers) release_reader(r);
        readers.clear();
        (void)mgr.transforms().unregister_local(marshaler, 0);
        MfReaderFixture::TearDown();
    }

    GuestAddr nv12_type(Marshaler& m, const Dec& d) {
        const GuestAddr out = out_ptr();
        if (mgr.create_object(m, MfIface::MediaType, out) != S_OK_HR) return 0;
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfMediaTypeObject>(t);
        obj->attrs.set_guid(m, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        obj->attrs.set_guid(m, mfguid::MF_MT_SUBTYPE, mft::MFVideoFormat_NV12);
        obj->attrs.set_u64(m, mfguid::MF_MT_FRAME_SIZE, (u64{d.w} << 32) | d.h);
        obj->attrs.set_u32(m, mfguid::MF_MT_DEFAULT_STRIDE, d.w);
        obj->attrs.set_u32(m, mfguid::MF_MT_SAMPLE_SIZE, d.w * d.h * 3 / 2);
        obj->attrs.set_u32(m, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
        obj->attrs.set_u32(m, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        if (d.rate.vt != 0) obj->attrs.set(m, d.rate);
        return t;
    }

    /// A guest IMFTransform H.264 decoder (synchronous: GetAttributes E_NOTIMPL).
    std::shared_ptr<Dec> make_decoder() {
        auto d = std::make_shared<Dec>();
        d->obj = make_fake({mft::IID_IMFTransform});
        FakeGuestObject& f = fake(d->obj);
        f.slots[7] = [d](Marshaler& m, const u64* a, usize) -> u32 {  // GetOutputStreamInfo
            if (a[1] != 0) return 0xC00D36B3u;  // MF_E_INVALIDSTREAMNUMBER
            if (!d->out_set) return kMfETransformTypeNotSet;
            const GuestAddr p = static_cast<GuestAddr>(a[2]);
            (void)m.write_u32(p, 0x1 | 0x2 | 0x4);  // WHOLE_SAMPLES | SINGLE_SAMPLE_PER_BUFFER | FIXED_SAMPLE_SIZE
            (void)m.write_u32(p + 4, d->w * d->h * 3 / 2);
            (void)m.write_u32(p + 8, 0);
            return S_OK_HR;
        };
        f.slots[8] = [](Marshaler&, const u64*, usize) -> u32 { return E_NOTIMPL_HR; };  // GetAttributes
        f.slots[14] = [this, d](Marshaler& m, const u64* a, usize) -> u32 {  // GetOutputAvailableType
            ++d->available;
            if (a[1] != 0) return 0xC00D36B3u;
            if (!d->in_set) return kMfETransformTypeNotSet;
            if (static_cast<u32>(a[2]) != 0) return kMfENoMoreTypes;
            const GuestAddr t = nv12_type(m, *d);
            return t && m.write_ptr(static_cast<GuestAddr>(a[3]), t).is_ok() ? S_OK_HR : E_OUTOFMEMORY_HR;
        };
        f.slots[15] = [this, d](Marshaler& m, const u64* a, usize) -> u32 {  // SetInputType
            ++d->set_input;
            const auto it = items(static_cast<GuestAddr>(a[2]));
            if (mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE) != mft::MFVideoFormat_H264) return 0xC00D36B4u;
            const u64 fs = mfconv::get_u64(it, mfguid::MF_MT_FRAME_SIZE).value_or(0);
            if (static_cast<u32>(a[3]) & 1) return S_OK_HR;  // MFT_SET_TYPE_TEST_ONLY
            d->w = static_cast<u32>(fs >> 32);
            d->h = static_cast<u32>(fs);
            if (const auto* r = mfconv::find(it, mfguid::MF_MT_FRAME_RATE)) d->rate = *r;
            d->in_set = true;
            (void)m;
            return S_OK_HR;
        };
        f.slots[16] = [this, d](Marshaler&, const u64* a, usize) -> u32 {  // SetOutputType
            ++d->set_output;
            const auto it = items(static_cast<GuestAddr>(a[2]));
            if (!d->in_set) return kMfETransformTypeNotSet;
            if (mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE) != mft::MFVideoFormat_NV12) return 0xC00D36B4u;
            if (mfconv::get_u64(it, mfguid::MF_MT_FRAME_SIZE).value_or(0) != ((u64{d->w} << 32) | d->h)) return 0xC00D36B4u;
            if (!(static_cast<u32>(a[3]) & 1)) d->out_set = true;
            return S_OK_HR;
        };
        f.slots[18] = [this, d](Marshaler& m, const u64* a, usize) -> u32 {  // GetOutputCurrentType
            if (!d->out_set) return kMfETransformTypeNotSet;
            const GuestAddr t = nv12_type(m, *d);
            return t && m.write_ptr(static_cast<GuestAddr>(a[2]), t).is_ok() ? S_OK_HR : E_OUTOFMEMORY_HR;
        };
        f.slots[23] = [d](Marshaler&, const u64* a, usize) -> u32 {  // ProcessMessage
            if (static_cast<u32>(a[1]) == 0) d->pending = false;  // MFT_MESSAGE_COMMAND_FLUSH
            return S_OK_HR;
        };
        f.slots[24] = [this, d](Marshaler&, const u64* a, usize) -> u32 {  // ProcessInput
            if (!d->in_set || !d->out_set) return kMfETransformTypeNotSet;
            if (d->pending) return kMfENotAccepting;
            auto so = mgr.samples().find(static_cast<GuestAddr>(a[2]));
            if (!so) return E_INVALIDARG_HR;
            d->in_time = so->sample_time().value_or(0);
            d->in_dur = so->sample_duration().value_or(0);
            d->in_times.push_back(d->in_time);
            d->pending = true;
            ++d->inputs;
            return S_OK_HR;
        };
        f.slots[25] = [this, d](Marshaler& m, const u64* a, usize) -> u32 {  // ProcessOutput
            const u32 ps = m.cpu_is_64bit() ? 8 : 4;
            const GuestAddr odb = static_cast<GuestAddr>(a[3]);
            if (!d->pending) return kMfETransformNeedMoreInput;
            if (d->change_w && !d->changed) {
                d->changed = true;
                d->w = d->change_w;
                d->h = d->change_h;
                d->out_set = false;
                ++d->changes;
                (void)m.write_u32(odb + 2 * ps, kMftOutputDataBufferFormatChange);
                return kMfETransformStreamChange;
            }
            if (!d->out_set) return kMfETransformTypeNotSet;
            const GuestAddr sample = static_cast<GuestAddr>(m.read_ptr(odb + ps).value_or(0));
            auto so = mgr.samples().find(sample);
            if (!so || so->buffers().empty()) return E_INVALIDARG_HR;
            const GuestAddr b = so->buffers()[0];
            GuestAddr p = 0;
            u32 mx = 0, cur = 0;
            const u32 len = d->w * d->h * 3 / 2;
            if (mgr.buffers().lock_any(m, b, p, &mx, &cur) != S_OK_HR) return E_INVALIDARG_HR;
            if (mx < len) {
                (void)mgr.buffers().unlock_any(m, b);
                return 0xC00D36B1u;  // MF_E_BUFFERTOOSMALL
            }
            for (u32 i = 0; i < len; ++i) (void)m.write_u8(p + i, kFill);
            (void)mgr.buffers().unlock_any(m, b);
            (void)mgr.buffers().set_current_length_any(m, b, len);
            so->set_sample_time(d->in_time);
            so->set_sample_duration(d->in_dur);
            d->pending = false;
            ++d->outputs;
            return S_OK_HR;
        };
        return d;
    }

    /// MFTRegisterLocal(factory, VIDEO_DECODER, H.264 -> NV12) handing out @p d.
    std::shared_ptr<FakeFactoryState> register_decoder(const std::shared_ptr<Dec>& d) {
        auto st = std::make_shared<FakeFactoryState>();
        st->instance = d->obj;
        const GuestAddr fa = make_fake_factory(st);
        EXPECT_EQ(mgr.transforms().register_local(marshaler, fa, nullptr, mft::MFT_CATEGORY_VIDEO_DECODER,
                                                  put_wstr(u"vitreo chain decoder"), 0, 1, h264_info, 1, nv12_info),
                  S_OK_HR);
        return st;
    }
    /// GetTransformForStream(@p stream, 0): the transform (released) or 0.
    GuestAddr first_transform(GuestAddr r, u32 stream) {
        const GuestAddr pcat = alloc(16), pt = out_ptr();
        if (rcall(r, rs::GetTransformForStream, {stream, 0, pcat, pt}) != 0) return 0;
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(pt));
        (void)mgr.runtime().release(marshaler, t);
        return t;
    }
    std::vector<u8> sample_bytes(GuestAddr sample) {
        auto so = mgr.samples().find(sample);
        if (!so || so->buffers().empty()) return {};
        GuestAddr p = 0;
        u32 mx = 0, cur = 0;
        const GuestAddr b = so->buffers()[0];
        if (mgr.buffers().lock_any(marshaler, b, p, &mx, &cur) != S_OK_HR) return {};
        auto bytes = read_bytes(p, cur);
        (void)mgr.buffers().unlock_any(marshaler, b);
        return bytes;
    }
    u64 frame_size(GuestAddr r, u32 stream) {
        const GuestAddr out = out_ptr();
        if (rcall(r, rs::GetCurrentMediaType, {stream, out}) != 0) return 0;
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        const u64 fs = mfconv::get_u64(items(t), mfguid::MF_MT_FRAME_SIZE).value_or(0);
        (void)mgr.table().release(marshaler, t);
        return fs;
    }

    GuestAddr h264_info{0}, nv12_info{0};
};

// A local H.264 decoder is listed first, so the reader activates it, keeps it
// as the stream's decoder and reads through it; without the registration the
// built-in decoder is back.
TEST_P(MfReaderChain, LocalDecoderWinsOverBuiltIn) {
    auto d = make_decoder();
    auto st = register_decoder(d);
    GuestAddr r = open_reader("av.mp4");
    ASSERT_NE(r, 0u);
    ASSERT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
    EXPECT_EQ(st->create_calls.load(), 1u);
    EXPECT_TRUE(d->in_set);
    EXPECT_TRUE(d->out_set);
    EXPECT_EQ(first_transform(r, rs::kFirstVideo), d->obj);
    EXPECT_EQ(transforms_row("local", r, rs::kFirstVideo), "local transforms: count=1 [MFT_CATEGORY_VIDEO_DECODER/GUID_NULL]");
    const u64 fs = frame_size(r, rs::kFirstVideo);
    EXPECT_EQ(fs, (u64{d->w} << 32) | d->h);
    for (int i = 0; i < 3; ++i) {
        Read x = read(r, rs::kFirstVideo);
        ASSERT_EQ(x.hr, 0u);
        ASSERT_NE(x.sample, 0u);
        EXPECT_EQ(x.flags, 0u) << i;  // no stream change: the type set stays current
        // One output per input, in decode order, with the input's time.
        ASSERT_GT(d->in_times.size(), static_cast<usize>(i));
        EXPECT_EQ(x.ts, d->in_times[i]) << i;
        const auto bytes = sample_bytes(x.sample);
        ASSERT_EQ(bytes.size(), usize{d->w} * d->h * 3 / 2);
        EXPECT_TRUE(std::all_of(bytes.begin(), bytes.end(), [](u8 b) { return b == kFill; }));
        drop(x);
    }
    EXPECT_GE(d->outputs, 3u);
    release_reader(r);
    // Unregistered: a new reader's decoder is the built-in one.
    ASSERT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
    r = open_reader("av.mp4");
    ASSERT_NE(r, 0u);
    ASSERT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
    const GuestAddr t = first_transform(r, rs::kFirstVideo);
    EXPECT_NE(t, 0u);
    EXPECT_NE(t, d->obj);
    EXPECT_EQ(st->create_calls.load(), 1u);
    Read x = read(r, rs::kFirstVideo);
    EXPECT_EQ(x.hr, 0u);
    EXPECT_NE(x.sample, 0u);
    drop(x);
    release_reader(r);
    EXPECT_EQ(fake_calls_after_free(d->obj), 0u);
}

// DISABLE_CONVERTERS: a decoder output only; no converter after it. Recorded
// over the built-in decoder; the same over a local one whose only output is NV12.
TEST_P(MfReaderChain, DisableConvertersRefusesRgb32) {
    const auto want = rec("mf_reader_probe").section("Reader types");
    const auto row = [&](const std::string& prefix) {
        for (const auto& l : want)
            if (l.rfind(prefix, 0) == 0) return l;
        ADD_FAILURE() << "no recorded row " << prefix;
        return std::string{};
    };
    const std::string rgb = row("DISABLE_CONVERTERS: SetCurrentMediaType(FIRST_VIDEO, RGB32)");
    const std::string nv12 = row("DISABLE_CONVERTERS: SetCurrentMediaType(FIRST_VIDEO, NV12)");
    const std::string list = row("DISABLE_CONVERTERS NV12 transforms:");
    const GuestAddr disable = attrs({u32_item(mfsrc::MF_READWRITE_DISABLE_CONVERTERS, 1)});
    for (bool local : {false, true}) {
        std::shared_ptr<Dec> d;
        if (local) {
            d = make_decoder();
            (void)register_decoder(d);
        }
        GuestAddr r = open_reader("av.mp4", disable);
        ASSERT_NE(r, 0u);
        EXPECT_EQ(sfmt("DISABLE_CONVERTERS: SetCurrentMediaType(FIRST_VIDEO, RGB32) -> %08x",
                       set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_RGB32)),
                  rgb) << "local=" << local;
        EXPECT_EQ(sfmt("DISABLE_CONVERTERS: SetCurrentMediaType(FIRST_VIDEO, NV12) -> %08x",
                       set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12)),
                  nv12) << "local=" << local;
        EXPECT_EQ(transforms_row("DISABLE_CONVERTERS NV12", r, rs::kFirstVideo), list) << "local=" << local;
        if (local) EXPECT_EQ(first_transform(r, rs::kFirstVideo), d->obj);
        Read x = read(r, rs::kFirstVideo);
        EXPECT_EQ(x.hr, 0u);
        EXPECT_NE(x.sample, 0u);
        drop(x);
        release_reader(r);
        if (local) ASSERT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
    }
    (void)mgr.table().release(marshaler, disable);
}

// A decoder's stream change mid-stream: the reader takes the new output type
// (same subtype), the next read carries CURRENTMEDIATYPECHANGED once, and
// GetCurrentMediaType answers the new type.
TEST_P(MfReaderChain, StreamChangeSurfacesAsCurrentMediaTypeChanged) {
    auto d = make_decoder();
    (void)register_decoder(d);
    GuestAddr r = open_reader("av.mp4");
    ASSERT_NE(r, 0u);
    ASSERT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
    ASSERT_EQ(first_transform(r, rs::kFirstVideo), d->obj);
    const u32 w0 = d->w, h0 = d->h;
    EXPECT_EQ(frame_size(r, rs::kFirstVideo), (u64{w0} << 32) | h0);
    d->change_w = w0 + 16;
    d->change_h = h0 + 32;
    const u32 sets_before = d->set_output;
    Read x = read(r, rs::kFirstVideo);
    ASSERT_EQ(x.hr, 0u);
    ASSERT_NE(x.sample, 0u);
    EXPECT_EQ(flag_text(x.flags), "MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED");
    EXPECT_EQ(d->changes, 1u);
    EXPECT_GT(d->set_output, sets_before);
    EXPECT_EQ(frame_size(r, rs::kFirstVideo), (u64{w0 + 16} << 32) | (h0 + 32));
    EXPECT_EQ(sample_bytes(x.sample).size(), usize{w0 + 16} * (h0 + 32) * 3 / 2);
    drop(x);
    // Once: the next read has no flag.
    x = read(r, rs::kFirstVideo);
    ASSERT_EQ(x.hr, 0u);
    EXPECT_EQ(x.flags, 0u);
    drop(x);
    release_reader(r);
}

INSTANTIATE_TEST_SUITE_P(, MfReaderChain, ::testing::Bool(), bits_name);

}  // namespace
