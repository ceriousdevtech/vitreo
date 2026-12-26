// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_dmo_face.hpp"

#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"
#include "winapi/media/mft/mft_transform_object.hpp"

namespace vitreo::winapi::inline mft {

using namespace mft;

namespace {

// IMediaObject slots (mediaobj.h).
enum : u32 {
    kGetStreamCount = 3, kGetInputStreamInfo, kGetOutputStreamInfo, kGetInputType, kGetOutputType, kSetInputType,
    kSetOutputType, kGetInputCurrentType, kGetOutputCurrentType, kGetInputSizeInfo, kGetOutputSizeInfo,
    kGetInputMaxLatency, kSetInputMaxLatency, kFlush, kDiscontinuity, kAllocateStreamingResources,
    kFreeStreamingResources, kGetInputStatus, kProcessInput, kProcessOutput, kLock,
};

class Scratch {
public:
    Scratch(MfRuntime& rt, u32 bytes) : m_rt(rt), m_addr(rt.task_alloc(bytes)) {}
    ~Scratch() { m_rt.task_free(m_addr); }
    [[nodiscard]] GuestAddr at(u32 off) const { return m_addr ? m_addr + off : 0; }
    [[nodiscard]] bool ok() const { return m_addr != 0; }

private:
    MfRuntime& m_rt;
    GuestAddr m_addr;
};

u32 buffer_call(MfRuntime& rt, Marshaler& m, GuestAddr buf, const char* method, std::initializer_list<u64> rest) {
    u64 args[4] = {buf};
    usize n = 1;
    for (u64 a : rest) args[n++] = a;
    return rt.call(m, buf, mft_slot(MfIface::LegacyMediaBuffer, method), args, n);
}

}  // namespace

u64 MftDmoFace::call(u32 slot, Marshaler& m) {
    const u32 stream = m.arg32(1);
    switch (slot) {
        case kGetStreamCount:
            if (m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(1), 1);  // "DMO GetStreamCount -> 00000000 in=1 out=1"
            (void)m.write_u32(m.arg_ptr(2), 1);
            return kSOk;
        case kGetInputStreamInfo:
        case kGetOutputStreamInfo:
            if (stream != 0) return kDmoEInvalidStreamIndex;  // "GetInputStreamInfo(stream 1) -> 80040201"
            if (m.arg_ptr(2) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(2), 0);  // "flags=0x0"
            return kSOk;
        case kGetInputType:
        case kGetOutputType: {
            if (stream != 0) return kDmoEInvalidStreamIndex;
            std::vector<mfconv::AmMediaType> list;
            // "MP3 DMO GetOutputType 0 before input -> 80040203"; the converters list both before.
            const u32 lhr = m_host.dmo_types(slot == kGetInputType, list);
            if (lhr != kSOk) return lhr;
            const u32 index = m.arg32(2);
            if (index >= list.size()) return kDmoENoMoreItems;  // "GetInputType 20 -> 80040206"
            const GuestAddr pmt = m.arg_ptr(3);
            if (pmt == 0) return kSOk;  // "GetInputType(index 0, NULL) -> 00000000"
            return mf_write_am(m_rt, m, pmt, list[index]);
        }
        case kSetInputType:
        case kSetOutputType: {
            if (stream != 0) return kDmoEInvalidStreamIndex;  // "SetInputType(stream 1) -> 80040201"
            const bool input = slot == kSetInputType;
            const u32 flags = m.arg32(3);
            if ((flags & ~(kDmoSetTypeTestOnly | kDmoSetTypeClear)) != 0) return kEInvalidArg;
            if (flags & kDmoSetTypeClear) {
                m_host.dmo_clear_type(input);  // "SetInputType CLEAR -> 00000000"
                return kSOk;
            }
            const GuestAddr pmt = m.arg_ptr(2);
            if (pmt == 0) return kEPointer;
            mfconv::AmMediaType am;
            if (!mf_read_am(m, pmt, am)) return kEPointer;
            return m_host.dmo_set_type(m, input, am, (flags & kDmoSetTypeTestOnly) != 0);
        }
        case kGetInputCurrentType:
        case kGetOutputCurrentType: {
            if (stream != 0) return kDmoEInvalidStreamIndex;
            mfconv::AmMediaType cur;
            const u32 chr = m_host.dmo_current(slot == kGetInputCurrentType, cur);
            if (chr != kSOk) return chr;  // "GetInputCurrentType before set -> 80040203"
            const GuestAddr pmt = m.arg_ptr(2);
            if (pmt == 0) return kEPointer;
            return mf_write_am(m_rt, m, pmt, cur);
        }
        case kGetInputSizeInfo: {
            if (stream != 0) return kDmoEInvalidStreamIndex;
            u32 size = 0, look = 0, align = 0;
            const u32 hr = m_host.dmo_size_info(true, size, look, align);
            if (hr != kSOk) return hr;  // "GetInputSizeInfo before set -> 80040203"
            if (m.arg_ptr(2) == 0 || m.arg_ptr(3) == 0 || m.arg_ptr(4) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(2), size);
            (void)m.write_u32(m.arg_ptr(3), look);
            (void)m.write_u32(m.arg_ptr(4), align);
            return kSOk;
        }
        case kGetOutputSizeInfo: {
            if (stream != 0) return kDmoEInvalidStreamIndex;
            u32 size = 0, look = 0, align = 0;
            const u32 hr = m_host.dmo_size_info(false, size, look, align);
            if (hr != kSOk) return hr;
            if (m.arg_ptr(2) == 0 || m.arg_ptr(3) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(2), size);
            (void)m.write_u32(m.arg_ptr(3), align);
            return kSOk;
        }
        case kGetInputMaxLatency:
        case kSetInputMaxLatency:
            return kENotImpl;  // "GetInputMaxLatency -> 80004001 30583" (untouched)
        case kFlush:
            m_host.dmo_flush();  // "DMO Flush -> 00000000"
            release(m, take_held());  // "MP3 DMO refs after Flush: AU 1 refs=1"
            return kSOk;
        case kDiscontinuity:
            if (stream != 0) return kDmoEInvalidStreamIndex;
            m_host.dmo_discontinuity();  // "DMO Discontinuity -> 00000000"
            return kSOk;
        case kAllocateStreamingResources:
        case kFreeStreamingResources:
        case kLock:
            return kSOk;  // "AllocateStreamingResources / FreeStreamingResources / Lock(1) / Lock(0) unbalanced -> 00000000"
        case kGetInputStatus:
            if (stream != 0) return kDmoEInvalidStreamIndex;
            if (m.arg_ptr(2) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(2), m_host.dmo_accepting() ? kDmoInputStatusAcceptData : 0u);  // "flags=0x1"
            return kSOk;
        case kProcessInput: return process_input(m);
        case kProcessOutput: return process_output(m);
        default: return kENotImpl;
    }
}

u32 MftDmoFace::process_input(Marshaler& m) {
    const u32 stream = m.arg32(1);
    const GuestAddr buf = m.arg_ptr(2);
    const u32 flags = m.arg32(3);
    const i64 ts = mft_arg_i64(m, 4);
    const i64 len = mft_arg_i64(m, m.cpu_is_64bit() ? 5 : 6);
    if (stream != 0) return kDmoEInvalidStreamIndex;
    if (buf == 0) return kEPointer;
    if (!m_host.dmo_configured()) return kDmoETypeNotSet;
    if (!m_host.dmo_accepting()) return kDmoENotAccepting;  // "ProcessInput again before output -> 80040204"
    Scratch s(m_rt, 16);
    if (!s.ok()) return kEOutOfMemory;
    (void)m.write_ptr(s.at(0), 0);
    (void)m.write_u32(s.at(8), 0);
    const u32 hr = buffer_call(m_rt, m, buf, "GetBufferAndLength", {s.at(0), s.at(8)});
    if (hr != kSOk) return hr;
    const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(s.at(0)).value_or(0));
    const u32 n = m.read_u32(s.at(8)).value_or(0);
    std::vector<u8> bytes(n);
    if (n && m.memory().read_bytes(data, bytes.data(), n).is_err()) return kEPointer;
    const bool hold = m_host.dmo_holds_input_buffer();
    if (hold) m_rt.add_ref(m, buf);  // IUnknown::AddRef: "MP3 DMO refs ProcessInput AU 0 -> 00000000 refs=2"
    const u32 ihr = m_host.dmo_input(m, std::move(bytes), flags, ts, len);
    if (!hold) return ihr;
    GuestAddr drop = buf;
    if (ihr == kSOk) {
        std::lock_guard<std::mutex> lock(m_mu);
        drop = m_held_buffer;  // none: the host accepted only with no input held
        m_held_buffer = buf;
    }
    release(m, drop);  // refused (another thread's input got in first): not held
    return ihr;
}

GuestAddr MftDmoFace::take_held() {
    std::lock_guard<std::mutex> lock(m_mu);
    const GuestAddr b = m_held_buffer;
    m_held_buffer = 0;
    return b;
}

void MftDmoFace::release(Marshaler& m, GuestAddr buffer) {
    if (buffer) (void)m_rt.release(m, buffer);  // IUnknown::Release, no lock held
}

void MftDmoFace::release_held(Marshaler& m) {
    release(m, take_held());  // "MP3 DMO refs after the object's release: AU 1 refs=1"
}

u32 MftDmoFace::process_output(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u32 count = m.arg32(2);
    const GuestAddr bufs = m.arg_ptr(3);
    const GuestAddr status = m.arg_ptr(4);
    if (count != 1) return kEInvalidArg;
    if (bufs == 0 || status == 0) return kEPointer;
    const GuestAddr at_status = bufs + (is64 ? 8 : 4), at_time = bufs + (is64 ? 16 : 8), at_len = bufs + (is64 ? 24 : 16);
    const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(bufs).value_or(0));
    (void)m.write_u32(status, 0);
    if (!m_host.dmo_configured()) return kDmoETypeNotSet;
    if (buf == 0) {
        (void)m.write_u32(at_status, m_host.dmo_output_due() ? kDmoOutputDataBufferIncomplete : 0u);
        return kSOk;
    }
    Scratch s(m_rt, 16);
    if (!s.ok()) return kEOutOfMemory;
    (void)m.write_ptr(s.at(0), 0);
    (void)m.write_u32(s.at(8), 0);
    u32 hr = buffer_call(m_rt, m, buf, "GetBufferAndLength", {s.at(0), s.at(8)});
    if (hr != kSOk) return hr;
    const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(s.at(0)).value_or(0));
    const u32 cur = m.read_u32(s.at(8)).value_or(0);
    hr = buffer_call(m_rt, m, buf, "GetMaxLength", {s.at(8)});
    if (hr != kSOk) return hr;
    const u32 max = m.read_u32(s.at(8)).value_or(0);
    MftDmoHost::Output out;
    hr = m_host.dmo_output(m, max > cur ? max - cur : 0, out);
    if (out.consumed) release(m, take_held());  // "MP3 DMO refs after ProcessOutput: AU 0 refs=1"
    if (hr != kSOk) {
        if (!out.leave_status) (void)m.write_u32(at_status, out.status);
        return hr;
    }
    if (out.status_only) {
        (void)m.write_u32(at_status, out.status);
        return kSOk;
    }
    hr = out.bytes.empty() || m.memory().write_bytes(data + cur, out.bytes.data(), out.bytes.size()).is_ok() ? kSOk : kEPointer;
    if (hr == kSOk) hr = buffer_call(m_rt, m, buf, "SetLength", {cur + static_cast<u32>(out.bytes.size())});
    if (hr != kSOk) {
        m_host.dmo_output_undo();
        return hr;
    }
    (void)m.write_u32(at_status, out.status);
    (void)m.write_u64(at_time, static_cast<u64>(out.time));
    (void)m.write_u64(at_len, static_cast<u64>(out.length));
    return kSOk;
}

}  // namespace vitreo::winapi::mft
