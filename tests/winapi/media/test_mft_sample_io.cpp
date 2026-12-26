// SPDX-License-Identifier: LGPL-2.1-only
//
// The new interface cells (slot counts from the SDK headers through
// tools/gen_mf_vtable_table.py) and MFT sample I/O over Vitreo's own samples
// / buffers and guest-implemented ones (Learn IMFSample, IMFMediaBuffer,
// IMF2DBuffer).
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

enum : u32 { SetUINT32 = 21, SetUINT64 = 22, GetUINT32 = 7, GetUINT64 = 8 };
enum : u32 { GetSampleTime = 35, SetSampleTime, GetSampleDuration, SetSampleDuration, GetBufferCount,
             GetBufferByIndex, ConvertToContiguousBuffer, AddBuffer };
enum : u32 { Lock = 3, Unlock = 4, GetCurrentLength = 5, SetCurrentLength = 6, GetMaxLength = 7 };
constexpr u32 kFourccNv12 = 0x3231564E;  // FCC('NV12')

class MftSampleIo : public MfPlatformFixture {
protected:
    GuestAddr make_sample() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr mem_buf(const std::vector<u8>& bytes, u32 max = 0) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, max ? max : std::max<u32>(1, u32(bytes.size())), out),
                  S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(out));
        const GuestAddr pp = out_ptr();
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, Lock, {pp, 0, 0}), S_OK_HR);
        if (!bytes.empty()) EXPECT_TRUE(memory.write_bytes(rd_ptr(pp), bytes.data(), bytes.size()).is_ok());
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), S_OK_HR);
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, SetCurrentLength, {u64(bytes.size())}), S_OK_HR);
        return b;
    }
    void add(GuestAddr sample, GuestAddr buffer) {
        EXPECT_EQ(hr(MfIface::Sample, sample, AddBuffer, {buffer}), S_OK_HR);
        EXPECT_EQ(release(MfIface::MediaBuffer, buffer), 1u);
    }
    // A guest IMFMediaBuffer over guest bytes: Lock / Unlock / GetMaxLength /
    // SetCurrentLength / GetCurrentLength.
    GuestAddr fake_buffer(const std::vector<u8>& bytes, u32 max, GuestAddr face_2d = 0) {
        const GuestAddr data = put_bytes(bytes.empty() ? std::vector<u8>(max ? max : 1) : bytes);
        auto len = std::make_shared<u32>(static_cast<u32>(bytes.size()));
        const GuestAddr b = make_fake({mft::IID_IMFMediaBuffer});
        FakeGuestObject& f = fake(b);
        f.slots[Lock] = [data, max, len](Marshaler& m, const u64* a, usize) {
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]), data);
            if (a[2]) (void)m.write_u32(static_cast<GuestAddr>(a[2]), max);
            if (a[3]) (void)m.write_u32(static_cast<GuestAddr>(a[3]), *len);
            return S_OK_HR;
        };
        f.slots[Unlock] = [](Marshaler&, const u64*, usize) { return S_OK_HR; };
        f.slots[GetMaxLength] = [max](Marshaler& m, const u64* a, usize) {
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), max);
            return S_OK_HR;
        };
        f.slots[SetCurrentLength] = [len](Marshaler&, const u64* a, usize) {
            *len = static_cast<u32>(a[1]);
            return S_OK_HR;
        };
        if (face_2d) {
            // QueryInterface(IID_IMF2DBuffer) answers with a separate object.
            f.slots[0] = [this, face_2d, b](Marshaler& m, const u64* a, usize) -> u32 {
                auto iid = m.read_struct<MfGuid>(static_cast<GuestAddr>(a[1]));
                if (iid.is_ok() && iid.value() == mft::IID_IMF2DBuffer) {
                    (void)m.write_ptr(static_cast<GuestAddr>(a[2]), face_2d);
                    ++fake(face_2d).refs;
                    return S_OK_HR;
                }
                if (iid.is_ok() && (iid.value() == mft::IID_IMFMediaBuffer || iid.value() == kIID_IUnknown)) {
                    (void)m.write_ptr(static_cast<GuestAddr>(a[2]), b);
                    ++fake(b).refs;
                    return S_OK_HR;
                }
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
                return E_NOINTERFACE_HR;
            };
        }
        return b;
    }
};

TEST_P(MftSampleIo, NewCellsHaveSdkSlotCounts) {
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::Transform), 26u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::CodecApi), 18u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::QualityAdvise), 8u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::QualityAdvise2), 9u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::RealTimeClient), 6u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::RealTimeClientEx), 6u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::MediaObject), 24u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::PropertyStore), 8u);
    // x86 stdcall bytes: this + DWORD, DWORD, MFT_OUTPUT_DATA_BUFFER*, DWORD*.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Transform, 25), 20u);
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::Transform, 25), "ProcessOutput");
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Transform, 21), 20u) << "SetOutputBounds(LONGLONG, LONGLONG)";
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Transform, 24), 16u);
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::MediaObject, 21), "ProcessInput");
    // ProcessInput(DWORD, IMediaBuffer*, DWORD, REFERENCE_TIME, REFERENCE_TIME).
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::MediaObject, 21), 32u);
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::CodecApi, 13), "SetValueWithNotify");
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::QualityAdvise2, 8), "NotifyQualityEvent");
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::PropertyStore, 7), "Commit");
    EXPECT_EQ(MfObjectTable::iid(MfIface::Transform), mft::IID_IMFTransform);
    EXPECT_EQ(MfObjectTable::iid(MfIface::CodecApi), mft::IID_ICodecAPI);
    EXPECT_EQ(MfObjectTable::iid(MfIface::PropertyStore), mft::IID_IPropertyStore);
    EXPECT_EQ(mft_slot(MfIface::Sample, "ConvertToContiguousBuffer"), 41u);
    EXPECT_EQ(mft_slot(MfIface::Buffer2D, "Lock2D"), 3u);
    // The new cells' thunks are registered under guest-invisible names.
    for (MfIface i : {MfIface::Transform, MfIface::MediaObject, MfIface::PropertyStore}) {
        for (u32 s = 0; s < MfObjectTable::slot_count(i); ++s)
            EXPECT_NE(index.find(MfObjectTable::slot_thunk_name(i, s)), index.end());
    }
    EXPECT_EQ(MfObjectTable::slot_thunk_name(MfIface::Transform, 24), "Vitreo_IMFTransform_24");
}

TEST_P(MftSampleIo, HostSampleFastPath) {
    const GuestAddr s = make_sample();
    add(s, mem_buf({1, 2, 3, 4, 5}));
    std::vector<u64> a;
    push64(a, 333333);
    EXPECT_EQ(hr(MfIface::Sample, s, SetSampleTime, a), S_OK_HR);
    EXPECT_EQ(hr(MfIface::Sample, s, SetSampleDuration, a), S_OK_HR);
    EXPECT_EQ(hr(MfIface::Sample, s, SetUINT32, {put_guid(mft::MFSampleExtension_CleanPoint), 1}), S_OK_HR);
    std::vector<u64> dts{put_guid(mft::MFSampleExtension_DecodeTimestamp)};
    push64(dts, 5);
    EXPECT_EQ(hr(MfIface::Sample, s, SetUINT64, dts), S_OK_HR);
    MftInputSample in;
    ASSERT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, in), S_OK_HR);
    EXPECT_TRUE(in.host_fast_path);
    EXPECT_EQ(in.bytes, (std::vector<u8>{1, 2, 3, 4, 5}));
    EXPECT_EQ(in.time, 333333);
    EXPECT_EQ(in.duration, 333333);
    EXPECT_TRUE(in.clean_point);
    EXPECT_FALSE(in.discontinuity);
    EXPECT_EQ(in.decode_timestamp, 5);
    EXPECT_EQ(in.buffer_count, 1u);
    // An empty sample: no time, no bytes.
    MftInputSample empty;
    ASSERT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, make_sample(), empty), S_OK_HR);
    EXPECT_FALSE(empty.time);
    EXPECT_FALSE(empty.duration);
    EXPECT_EQ(empty.buffer_count, 0u);
    EXPECT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, 0, empty), E_POINTER_HR);
}

TEST_P(MftSampleIo, GuestSampleThroughVtable) {
    const GuestAddr buf = fake_buffer({9, 8, 7}, 16);
    const GuestAddr s = make_fake({mft::IID_IMFSample});
    FakeGuestObject& f = fake(s);
    f.slots[GetSampleTime] = [](Marshaler&, const u64*, usize) { return kMfENoSampleTimestamp; };
    f.slots[GetSampleDuration] = [](Marshaler& m, const u64* a, usize) {
        (void)m.write_u64(static_cast<GuestAddr>(a[1]), 333333);
        return S_OK_HR;
    };
    f.slots[GetUINT32] = [](Marshaler& m, const u64* a, usize) -> u32 {
        auto key = m.read_struct<MfGuid>(static_cast<GuestAddr>(a[1]));
        if (key.is_ok() && key.value() == mft::MFSampleExtension_Discontinuity) {
            (void)m.write_u32(static_cast<GuestAddr>(a[2]), 1);
            return S_OK_HR;
        }
        return kMfEAttributeNotFound;
    };
    f.slots[GetUINT64] = [](Marshaler&, const u64*, usize) { return kMfEAttributeNotFound; };
    f.slots[GetBufferCount] = [](Marshaler& m, const u64* a, usize) {
        (void)m.write_u32(static_cast<GuestAddr>(a[1]), 1);
        return S_OK_HR;
    };
    f.slots[ConvertToContiguousBuffer] = [this, buf](Marshaler& m, const u64* a, usize) {
        (void)m.write_ptr(static_cast<GuestAddr>(a[1]), buf);
        ++fake(buf).refs;
        return S_OK_HR;
    };
    MftInputSample in;
    ASSERT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, in), S_OK_HR);
    EXPECT_FALSE(in.host_fast_path);
    EXPECT_EQ(in.bytes, (std::vector<u8>{9, 8, 7}));
    EXPECT_FALSE(in.time) << "MF_E_NO_SAMPLE_TIMESTAMP = no time";
    EXPECT_EQ(in.duration, 333333);
    EXPECT_TRUE(in.discontinuity);
    EXPECT_FALSE(in.clean_point);
    EXPECT_FALSE(in.decode_timestamp);
    EXPECT_EQ(fake_refs(buf), 1u) << "the contiguous buffer reference is released";
    // A failing ConvertToContiguousBuffer is returned as is.
    fake(s).slots[ConvertToContiguousBuffer] = [](Marshaler&, const u64*, usize) { return kEFail; };
    EXPECT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, in), kEFail);
    // Only MF_E_ATTRIBUTENOTFOUND means "attribute absent"; any other getter
    // failure is the read's result (header contract).
    fake(s).slots[GetUINT64] = [](Marshaler&, const u64*, usize) { return kMfEInvalidType; };
    EXPECT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, in), kMfEInvalidType);
    fake(s).slots[GetUINT64] = [](Marshaler&, const u64*, usize) { return kMfEAttributeNotFound; };
    fake(s).slots[GetUINT32] = [](Marshaler&, const u64*, usize) { return kEUnexpected; };
    EXPECT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, in), kEUnexpected);
}

TEST(MftSlotLookup, UnknownMethodNameAborts) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH((void)mft_slot(MfIface::Sample, "ConvertToContiguousBufer"), "has no method");
}

TEST_P(MftSampleIo, MultiBufferInputIsContiguous) {
    const GuestAddr s = make_sample();
    add(s, mem_buf({'a', 'b'}));
    add(s, mem_buf({}));
    add(s, mem_buf({'c', 'd'}));
    MftInputSample in;
    ASSERT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, in), S_OK_HR);
    EXPECT_EQ(std::string(in.bytes.begin(), in.bytes.end()), "abcd");
    EXPECT_EQ(in.buffer_count, 3u);
}

TEST_P(MftSampleIo, OutputHonoursLock2DPitch) {
    // A Vitreo 2D buffer: Lock2D's pitch.
    {
        const GuestAddr s = make_sample();
        const GuestAddr out = out_ptr();
        ASSERT_EQ(mgr.buffers().create_2d(marshaler, 176, 144, kFourccNv12, false, out), S_OK_HR);
        const GuestAddr b2 = static_cast<GuestAddr>(rd_ptr(out));
        add(s, b2);
        MftOutputTarget t;
        ASSERT_EQ(MftOutputTarget::open(mgr.runtime(), marshaler, s, t), S_OK_HR);
        EXPECT_TRUE(t.present());
        EXPECT_TRUE(t.has_buffer());
        EXPECT_TRUE(t.is_2d());
        GuestAddr data = 0;
        i32 pitch = 0;
        ASSERT_EQ(t.lock(marshaler, data, pitch), S_OK_HR);
        EXPECT_NE(data, 0u);
        EXPECT_GE(pitch, 176);
        EXPECT_EQ(t.unlock(marshaler, 38016), S_OK_HR);
        t.close(marshaler);
    }
    // A guest IMF2DBuffer with a bottom-up pitch.
    {
        const GuestAddr face = make_fake({mft::IID_IMF2DBuffer});
        const GuestAddr scan0 = alloc(512 * 4) + 512 * 3;
        fake(face).slots[3] = [scan0](Marshaler& m, const u64* a, usize) {
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]), scan0);
            (void)m.write_u32(static_cast<GuestAddr>(a[2]), static_cast<u32>(-512));
            return S_OK_HR;
        };
        fake(face).slots[4] = [](Marshaler&, const u64*, usize) { return S_OK_HR; };
        fake(face).refs = 0;  // owned by the buffer's QueryInterface
        const GuestAddr buf = fake_buffer({}, 4096, face);
        const GuestAddr s = make_fake({mft::IID_IMFSample});
        fake(s).slots[GetBufferCount] = [](Marshaler& m, const u64* a, usize) {
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), 1);
            return S_OK_HR;
        };
        fake(s).slots[GetBufferByIndex] = [this, buf](Marshaler& m, const u64* a, usize) {
            EXPECT_EQ(a[1], 0u);
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), buf);
            ++fake(buf).refs;
            return S_OK_HR;
        };
        MftOutputTarget t;
        ASSERT_EQ(MftOutputTarget::open(mgr.runtime(), marshaler, s, t), S_OK_HR);
        EXPECT_TRUE(t.is_2d());
        EXPECT_EQ(t.max_length(), 4096u);
        GuestAddr data = 0;
        i32 pitch = 0;
        ASSERT_EQ(t.lock(marshaler, data, pitch), S_OK_HR);
        EXPECT_EQ(pitch, -512);
        EXPECT_EQ(data, scan0);
        EXPECT_EQ(t.unlock(marshaler, 100), S_OK_HR);
        t.close(marshaler);
        EXPECT_EQ(fake_refs(buf), 1u);
        EXPECT_EQ(fake_refs(face), 0u);
    }
    // A plain memory buffer: Lock, pitch 0, its max length.
    {
        const GuestAddr s = make_sample();
        add(s, mem_buf({}, 100));
        MftOutputTarget t;
        const u32 calls_before = vtable_calls.load();
        ASSERT_EQ(MftOutputTarget::open(mgr.runtime(), marshaler, s, t), S_OK_HR);
        EXPECT_TRUE(t.host_fast_path()) << "a Vitreo sample over a Vitreo memory buffer";
        EXPECT_FALSE(t.is_2d());
        EXPECT_EQ(t.max_length(), 100u);
        GuestAddr data = 0;
        i32 pitch = 7;
        ASSERT_EQ(t.lock(marshaler, data, pitch), S_OK_HR);
        EXPECT_EQ(pitch, 0);
        EXPECT_EQ(t.unlock(marshaler, 60), S_OK_HR);
        EXPECT_EQ(t.set_time(marshaler, 1000, 333333), S_OK_HR);
        EXPECT_EQ(t.set_u32_attribute(marshaler, mft::MFSampleExtension_CleanPoint, 1), S_OK_HR);
        EXPECT_EQ(t.set_u64_attribute(marshaler, mft::MFSampleExtension_DecodeTimestamp, 77), S_OK_HR);
        t.close(marshaler);
        EXPECT_EQ(vtable_calls.load(), calls_before) << "the fast path makes no guest call";
        MftInputSample back;
        ASSERT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, back), S_OK_HR);
        EXPECT_EQ(back.bytes.size(), 60u);
        EXPECT_EQ(back.time, 1000);
        EXPECT_EQ(back.duration, 333333);
        EXPECT_TRUE(back.clean_point);
        EXPECT_EQ(back.decode_timestamp, 77);
        MftOutputTarget t2;
        ASSERT_EQ(MftOutputTarget::open(mgr.runtime(), marshaler, s, t2), S_OK_HR);
        EXPECT_EQ(t2.delete_attribute(marshaler, mft::MFSampleExtension_CleanPoint), S_OK_HR);
        t2.close(marshaler);
        ASSERT_EQ(mft_read_input_sample(mgr.runtime(), marshaler, s, back), S_OK_HR);
        EXPECT_FALSE(back.clean_point);
    }
}

TEST_P(MftSampleIo, NoSampleTarget) {
    MftOutputTarget t;
    ASSERT_EQ(MftOutputTarget::open(mgr.runtime(), marshaler, 0, t), S_OK_HR);
    EXPECT_FALSE(t.present());
    EXPECT_FALSE(t.has_buffer());
    MftOutputTarget e;
    ASSERT_EQ(MftOutputTarget::open(mgr.runtime(), marshaler, make_sample(), e), S_OK_HR);
    EXPECT_TRUE(e.present());
    EXPECT_FALSE(e.has_buffer());
    GuestAddr d = 0;
    i32 p = 0;
    EXPECT_EQ(e.lock(marshaler, d, p), E_POINTER_HR);
}

INSTANTIATE_TEST_SUITE_P(, MftSampleIo, ::testing::Bool(), bits_name);

}  // namespace
