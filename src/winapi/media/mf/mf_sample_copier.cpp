// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_sample_copier.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"

#include <vector>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfguid;

constexpr u32 kMfEUnexpected = 0xC00D36BBu;  // mferror.h MF_E_UNEXPECTED
// IMFMediaType::IsEqual flags (mfobjects.h MF_MEDIATYPE_EQUAL_*).
constexpr u32 kEqualMajor = 0x1, kEqualFormatData = 0x4;
enum : u32 { kGetStreamLimits = 3, kGetStreamCount = 4 };

/// The stream size a type gives ("copier type ...: in size"), and the
/// HRESULT SetInputType / SetOutputType return after storing it.
u32 stream_size(const mfconv::Items& t, u32& size) {
    size = 0;
    // "copier type empty: SetInputType -> c00d36e6".
    const auto major = mfconv::get_guid(t, MF_MT_MAJOR_TYPE);
    if (!major) return kMfEAttributeNotFound;
    // "copier type pcm: SetInputType -> c00d36e6 ... in size -> 00000000 4" (the
    // block alignment), "pcm no block align ... in size -> 00000000 0".
    if (*major == MFMediaType_Audio) size = mfconv::get_u32(t, MF_MT_AUDIO_BLOCK_ALIGNMENT).value_or(0);
    // "video major only", "video no subtype 64x48", "nv12 no size" (and every
    // audio type): MF_E_ATTRIBUTENOTFOUND; MF_MT_SAMPLE_SIZE is not used
    // ("nv12 64x48 sample size 999 ... in size -> 00000000 4608").
    const auto sub = mfconv::get_guid(t, MF_MT_SUBTYPE);
    if (!sub) return kMfEAttributeNotFound;
    const auto fs = mfconv::get_u64(t, MF_MT_FRAME_SIZE);
    if (!fs) return kMfEAttributeNotFound;
    // MFCalculateImageSize: "rgb32 64x48 ... 12288", "yuy2 63x47 ... 6016",
    // "h264 64x48: SetInputType -> 80070057".
    u32 bytes = 0;
    const u32 hr = mf_calculate_image_size(*sub == base_with(sub->data1), sub->data1, static_cast<u32>(*fs >> 32),
                                           static_cast<u32>(*fs), &bytes);
    if (hr != kSOk) return hr;
    size = bytes;
    return kSOk;
}

// IMFSample methods of a guest sample (Vitreo's are read directly).
u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr self, const char* method, std::initializer_list<u64> rest) {
    u64 args[6] = {self};
    usize n = 1;
    for (u64 a : rest) args[n++] = a;
    return rt.call(m, self, mft_slot(MfIface::Sample, method), args, n);
}
u32 vcall64(MfRuntime& rt, Marshaler& m, GuestAddr self, const char* method, i64 v) {
    if (m.cpu_is_64bit()) return vcall(rt, m, self, method, {static_cast<u64>(v)});
    return vcall(rt, m, self, method, {static_cast<u64>(v) & 0xFFFFFFFFu, static_cast<u64>(v) >> 32});
}

/// A sample's buffers, Vitreo's or the guest's (each holding one reference).
struct SampleView {
    MfRuntime& rt;
    std::shared_ptr<MfSampleObject> host;
    GuestAddr cell{0};
    std::vector<GuestAddr> buffers;
    bool owns_refs{false};

    SampleView(MfRuntime& r, GuestAddr c) : rt(r), host(r.table.find_as<MfSampleObject>(c)), cell(c) {}
    u32 open(Marshaler& m, GuestAddr scratch) {
        if (host) {
            buffers = host->buffers();
            return kSOk;
        }
        owns_refs = true;
        u32 hr = vcall(rt, m, cell, "GetBufferCount", {scratch});
        if (hr != kSOk) return hr;
        const u32 n = m.read_u32(scratch).value_or(0);
        for (u32 i = 0; i < n; ++i) {
            (void)m.write_ptr(scratch, 0);
            hr = vcall(rt, m, cell, "GetBufferByIndex", {i, scratch});
            if (hr != kSOk) return hr;
            buffers.push_back(static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0)));
        }
        return kSOk;
    }
    void close(Marshaler& m) {
        if (owns_refs)
            for (GuestAddr b : buffers) (void)rt.release(m, b);
        buffers.clear();
    }
};

}  // namespace

MfSampleCopierMft::MfSampleCopierMft(MfPlatManager& mgr) : MfTransformObject(mgr.runtime()), m_mgr(mgr) {}

void MfSampleCopierMft::on_final_release(Marshaler& m) {
    GuestAddr held = 0, attrs = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        held = m_held;
        attrs = m_attrs_cell;
        m_held = 0;
        m_attrs_cell = 0;
    }
    if (held) (void)rt().release(m, held);
    if (attrs) (void)rt().release(m, attrs);
}

const std::vector<MfIface>& MfSampleCopierMft::companions() const {
    // "copier QI IID_IMFAttributes / IID_IMFGetService / IID_IMFShutdown / ... -> 80004002".
    static const std::vector<MfIface> none;
    return none;
}

u64 MfSampleCopierMft::call_companion(MfIface, u32, Marshaler&) { return kENotImpl; }

std::optional<u64> MfSampleCopierMft::call_stream_shape(u32 slot, Marshaler& m) {
    // "copier GetStreamLimits(NULL...) -> 00000000", "GetStreamCount(NULL, NULL) -> 00000000":
    // the counts are written where a pointer is given ("in=1..1 out=1..1", "in=1 out=1").
    if (slot == kGetStreamLimits) {
        for (usize i = 1; i <= 4; ++i)
            if (m.arg_ptr(i) != 0) (void)m.write_u32(m.arg_ptr(i), 1);
        return kSOk;
    }
    if (slot == kGetStreamCount) {
        for (usize i = 1; i <= 2; ++i)
            if (m.arg_ptr(i) != 0) (void)m.write_u32(m.arg_ptr(i), 1);
        return kSOk;
    }
    return std::nullopt;  // GetStreamIDs / AddInputStreams / DeleteInputStream: E_NOTIMPL
}

u32 MfSampleCopierMft::get_input_stream_info(Marshaler&, MftInputStreamInfo& out) {
    // "copier no type input info -> 00000000 flags=0 size=0 lookahead=0 align=0 latency=0",
    // "after input input info -> ... size=4608".
    std::lock_guard<std::mutex> lock(m_mu);
    out = MftInputStreamInfo{};
    out.size = m_in_size;
    return kSOk;
}

u32 MfSampleCopierMft::get_output_stream_info(Marshaler&, MftOutputStreamInfo& out) {
    // "copier no type output info -> 00000000 flags=0 size=0 align=0"; the flags
    // say the caller provides the output samples.
    std::lock_guard<std::mutex> lock(m_mu);
    out = MftOutputStreamInfo{};
    out.size = m_out_size;
    return kSOk;
}

u32 MfSampleCopierMft::get_attributes(Marshaler& m, GuestAddr out) {
    GuestAddr cell = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_attrs) {
            // "copier attributes count -> 00000000 1", "MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE -> 00000000 u32=1".
            m_attrs = std::make_shared<MfAttributeObject>(rt());
            m_attrs->attrs.set_u32(m, mft::MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, 1);
            m_attrs_cell = rt().table.create(m, m_attrs, MfIface::Attributes);
        }
        cell = m_attrs_cell;
    }
    if (cell == 0) return kEOutOfMemory;
    rt().add_ref(m, cell);
    (void)m.write_ptr(out, cell);
    return kSOk;
}

// "copier GetOutputStreamAttributes -> 80004001", "SetOutputBounds -> 80004001",
// "ProcessEvent(0, NULL) -> 80004001".
u32 MfSampleCopierMft::get_output_stream_attributes(Marshaler&, GuestAddr) { return kENotImpl; }
u32 MfSampleCopierMft::set_output_bounds(i64, i64) { return kENotImpl; }
u32 MfSampleCopierMft::process_event(Marshaler&, GuestAddr) { return kENotImpl; }

u32 MfSampleCopierMft::publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out) {
    auto obj = std::make_shared<MfMediaTypeObject>(rt());
    for (const auto& it : items) obj->attrs.set(m, it);
    return m_mgr.publish(m, obj, MfIface::MediaType, out);
}

u32 MfSampleCopierMft::get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (input) {
            // "copier rules input avail[0] MF_MT_MAJOR_TYPE -> ... MFMediaType_Video",
            // "[1] ... MFMediaType_Audio", "[2] -> c00d36b9", whatever the input type.
            if (index > 1) return kMfENoMoreTypes;
            mfconv::put_guid(t, MF_MT_MAJOR_TYPE, index == 0 ? MFMediaType_Video : MFMediaType_Audio);
        } else {
            // "copier no type output avail[0] -> c00d36b9"; "after input output avail[0] count -> 3"
            // (the input type), "[1] -> c00d36b9"; an output type alone gives none
            // ("rules output avail[0] output only -> c00d36b9").
            if (!m_in || index != 0) return kMfENoMoreTypes;
            t = *m_in;
        }
    }
    return publish_type(m, t, out);
}

u32 MfSampleCopierMft::get_current_type(Marshaler& m, bool input, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const auto& cur = input ? m_in : m_out;
        if (!cur) return kMfETransformTypeNotSet;  // "no type GetInputCurrentType -> c00d6d60"
        t = *cur;  // a copy: "copier input current is the set object: other"
    }
    return publish_type(m, t, out);
}

u32 MfSampleCopierMft::set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) {
    const bool test_only = (flags & kMftSetTypeTestOnly) != 0;
    std::optional<mfconv::Items> items;
    if (type != 0) {
        u32 hr = kSOk;
        items = m_mgr.types().read_type(m, type, hr);
        if (!items) return hr;
    }
    std::lock_guard<std::mutex> lock(m_mu);
    if (input) {
        // "SetInputType(nv12, TEST_ONLY) -> 00000000" with nothing set after it;
        // "rules SetInputType(h264, TEST_ONLY) -> 00000000": the test checks nothing.
        if (test_only) return kSOk;
        if (!items) {
            // "SetInputType(NULL) with output -> 00000000", "input cleared GetOutputCurrentType -> 00000000".
            m_in.reset();
            return kSOk;
        }
        // The type is stored before its size is computed: "copier type empty: SetInputType ->
        // c00d36e6 current -> 00000000"; a failure leaves size 0 ("sizes after failed retype:
        // in=0 out=4608").
        m_in = std::move(items);
        const u32 hr = stream_size(*m_in, m_in_size);
        // "rules after input with output GetOutputCurrentType -> c00d6d60": a new input
        // clears the output type; with a sample held the change is reported
        // ("more after retype ProcessOutput -> c00d6d61 ... FORMAT_CHANGE"), without one it is
        // not ("rules ProcessOutput sample after retype -> c00d6d60").
        m_out.reset();
        if (m_held != 0) m_stream_change = true;
        return hr;
    }
    if (!items) {
        if (test_only) return kSOk;
        m_out.reset();  // "SetOutputType(NULL) clears -> 00000000"; the size stays
        return kSOk;
    }
    if (m_in) {
        // "copier type empty: SetOutputType -> 80070057" (IsEqual's refusal of a type without
        // a major type); "SetOutputType(rgb32) / (nv12 128x96) / (pcm) -> c00d36b4"; extra
        // attributes on either side are accepted ("out extra interlace", "in extra out base");
        // a subset is accepted and then sized ("out without frame size -> c00d36e6").
        u32 eq = 0;
        const u32 hr = mf_media_type_equal_flags(*m_in, *items, eq);
        if (hr == kEInvalidArg) return hr;
        if ((eq & (kEqualMajor | kEqualFormatData)) != (kEqualMajor | kEqualFormatData)) return kMfEInvalidMediaType;
    }
    // "SetOutputType(nv12, TEST_ONLY) -> 00000000", "after output test only GetOutputCurrentType -> c00d6d60".
    if (test_only) return kSOk;
    m_out = std::move(items);
    m_stream_change = false;
    // "rules SetOutputType(nv12) no input -> 00000000", "out size no input -> 00000000 4608".
    return stream_size(*m_out, m_out_size);
}

u32 MfSampleCopierMft::get_input_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in) return kMfETransformTypeNotSet;  // "no type GetInputStatus -> c00d6d60"
    // "holding input GetInputStatus -> 00000000 0"; "after input ... ACCEPT_DATA".
    (void)m.write_u32(flags, m_held != 0 ? 0u : kMftInputStatusAcceptData);
    return kSOk;
}

u32 MfSampleCopierMft::get_output_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "after input GetOutputStatus -> c00d6d60": both types are needed.
    if (!m_in || !m_out) return kMfETransformTypeNotSet;
    (void)m.write_u32(flags, m_held != 0 ? kMftOutputStatusSampleReady : 0u);
    return kSOk;
}

u32 MfSampleCopierMft::process_message(Marshaler& m, u32 message, u64) {
    // Every message succeeds ("copier message 0x12345 -> 00000000"); a flush drops the held
    // sample ("after flush ProcessOutput -> c00d6d72"); a drain changes nothing ("draining
    // ProcessOutput -> 00000000", "ProcessInput after drain -> 00000000").
    if (message != kMftMessageCommandFlush) return kSOk;
    GuestAddr held = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        held = m_held;
        m_held = 0;
        m_taken = false;
        m_stream_change = false;
    }
    if (held) (void)rt().release(m, held);
    return kSOk;
}

u32 MfSampleCopierMft::process_input(Marshaler& m, GuestAddr sample, u32) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in) return kMfETransformTypeNotSet;          // "ProcessInput no type -> c00d6d60"
        if (sample == 0) return kEPointer;                  // "ProcessInput(NULL) -> 80004003"
        if (m_held != 0) return kMfENotAccepting;          // "ProcessInput again -> c00d36b5"
        m_held = sample;  // the output type is not needed ("ProcessInput(input only) -> 00000000")
    }
    rt().add_ref(m, sample);
    return kSOk;
}

u32 MfSampleCopierMft::process_output(Marshaler& m, u32, MftOutputBuffer& b, GuestAddr) {
    GuestAddr held = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (b.stream_id != 0) return kMfEInvalidStreamNumber;  // "ProcessOutput(stream id 1) -> c00d36b3"
        if (!m_in) return kMfETransformTypeNotSet;             // "no type ProcessOutput -> c00d6d60"
        if (!m_out) {
            if (!m_stream_change) return kMfETransformTypeNotSet;  // "output cleared ProcessOutput -> c00d6d60"
            b.status = kMftOutputDataBufferFormatChange;
            write_output_buffer(m, b);
            return kMfETransformStreamChange;  // "after retype ProcessOutput -> c00d6d61 ... FORMAT_CHANGE"
        }
        if (m_held == 0) return kMfETransformNeedMoreInput;  // "no input ProcessOutput -> c00d6d72"
        // Windows faults here ("ProcessOutput(NULL sample) holding input: exception c0000005").
        if (b.sample == 0) return kEPointer;
        // The hold's reference moves to this call while guest calls run (no MF lock held).
        held = m_held;
        m_held = 0;
        m_taken = true;
    }
    const u32 hr = copy_sample(m, held, b.sample);
    bool keep = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // A failure keeps the input held ("small buffer retry ProcessOutput -> 00000000"),
        // unless a flush or new input came in meanwhile.
        keep = hr != kSOk && m_taken && m_held == 0;
        if (keep) m_held = held;
        m_taken = false;
    }
    if (!keep) (void)rt().release(m, held);
    if (hr != kSOk) return hr;
    // dwStatus 0, pEvents untouched, pdwStatus never written ("status=unchanged dwStatus=0").
    b.status = 0;
    write_output_buffer(m, b);
    return kSOk;
}

u32 MfSampleCopierMft::copy_sample(Marshaler& m, GuestAddr in_cell, GuestAddr out_cell) {
    MfRuntime& r = rt();
    const GuestAddr scratch = r.task_alloc(16);
    if (scratch == 0) return kEOutOfMemory;
    SampleView in(r, in_cell), out(r, out_cell);
    u32 hr = in.open(m, scratch);
    if (hr == kSOk) hr = out.open(m, scratch);
    MfBuffers& bufs = m_mgr.buffers();
    if (hr == kSOk && !out.buffers.empty()) {
        // "no buffers ProcessOutput -> 80070057": data is wanted and the input has none.
        if (in.buffers.empty()) hr = kEInvalidArg;
        u32 total = 0, max = 0;
        for (GuestAddr bf : in.buffers) {
            u32 cur = 0;
            if (hr == kSOk) hr = bufs.current_length_any(m, bf, cur);
            total += cur;
        }
        const GuestAddr dest = out.buffers.front();
        if (hr == kSOk) hr = bufs.max_length_any(m, dest, max);
        // "small buffer ProcessOutput -> c00d36bb"; "two 100-byte buffers -> c00d36bb": only the
        // first output buffer is written ("200+100(len 10) buffers -> ... len0=150 len1=10").
        if (hr == kSOk && max < total) hr = kMfEUnexpected;
        GuestAddr dst = 0;
        if (hr == kSOk) hr = bufs.lock_any(m, dest, dst, nullptr, nullptr);
        if (hr == kSOk) {
            u32 at = 0;
            std::vector<u8> bytes;
            for (GuestAddr bf : in.buffers) {
                GuestAddr src = 0;
                u32 cur = 0;
                if ((hr = bufs.lock_any(m, bf, src, nullptr, &cur)) != kSOk) break;
                bytes.resize(cur);
                if (cur != 0 && (m.memory().read_bytes(src, bytes.data(), cur).is_err() ||
                                 m.memory().write_bytes(dst + at, bytes.data(), cur).is_err()))
                    hr = kEPointer;
                (void)bufs.unlock_any(m, bf);
                if (hr != kSOk) break;
                at += cur;
            }
            (void)bufs.unlock_any(m, dest);
            if (hr == kSOk) hr = bufs.set_current_length_any(m, dest, total);  // "max=200 len=150"
        }
    }
    in.close(m);
    out.close(m);
    if (hr != kSOk) {
        r.task_free(scratch);
        return hr;
    }
    // Times only when the input has them ("no time into timed -> ... time 55 duration 44"),
    // the flags, then the attributes: CopyAllItems replaces the output's ("stale
    // Discontinuity -> c00d36e6", "attribute count -> 2").
    std::optional<i64> time, duration;
    u32 flags = 0;
    if (in.host) {
        time = in.host->sample_time();
        duration = in.host->sample_duration();
        flags = in.host->sample_flags();
    } else {
        if (vcall(r, m, in_cell, "GetSampleTime", {scratch}) == kSOk)
            time = static_cast<i64>(m.read_u64(scratch).value_or(0));
        if (vcall(r, m, in_cell, "GetSampleDuration", {scratch}) == kSOk)
            duration = static_cast<i64>(m.read_u64(scratch).value_or(0));
        if (vcall(r, m, in_cell, "GetSampleFlags", {scratch}) == kSOk) flags = m.read_u32(scratch).value_or(0);
    }
    if (out.host) {
        if (time) out.host->set_sample_time(*time);
        if (duration) out.host->set_sample_duration(*duration);
        out.host->set_sample_flags(flags);
    } else {
        if (time) hr = vcall64(r, m, out_cell, "SetSampleTime", *time);
        if (hr == kSOk && duration) hr = vcall64(r, m, out_cell, "SetSampleDuration", *duration);
        if (hr == kSOk) hr = vcall(r, m, out_cell, "SetSampleFlags", {flags});
    }
    r.task_free(scratch);
    if (hr != kSOk) return hr;
    if (in.host) return in.host->attrs.copy_to(m, out_cell);
    return vcall(r, m, in_cell, "CopyAllItems", {out_cell});
}

u32 mf_create_sample_copier(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return kEPointer;  // "MFCreateSampleCopierMFT(NULL) -> 80004003"
    auto obj = std::make_shared<MfSampleCopierMft>(mgr);
    const GuestAddr cell = mgr.table().create(m, obj, MfIface::Transform);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)mgr.table().release(m, cell);
        return kEPointer;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::mf
