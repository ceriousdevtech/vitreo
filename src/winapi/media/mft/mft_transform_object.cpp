// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_transform_object.hpp"

#include "winapi/media/mft/mft_constants.hpp"

namespace vitreo::winapi::inline mft {

namespace {

// IMFTransform slots (mftransform.h, mf_vtable_table.inc).
enum : u32 {
    kGetStreamLimits = 3, kGetStreamCount, kGetStreamIDs, kGetInputStreamInfo, kGetOutputStreamInfo,
    kGetAttributes, kGetInputStreamAttributes, kGetOutputStreamAttributes, kDeleteInputStream,
    kAddInputStreams, kGetInputAvailableType, kGetOutputAvailableType, kSetInputType, kSetOutputType,
    kGetInputCurrentType, kGetOutputCurrentType, kGetInputStatus, kGetOutputStatus, kSetOutputBounds,
    kProcessEvent, kProcessMessage, kProcessInput, kProcessOutput,
};

}  // namespace

i64 mft_arg_i64(Marshaler& m, usize i) {
    if (m.cpu_is_64bit()) return static_cast<i64>(m.arg(i));
    return static_cast<i64>((m.arg(i) & 0xFFFFFFFFull) | (m.arg(i + 1) << 32));
}

std::optional<MfIface> MfTransformObject::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::Transform)) return MfIface::Transform;
    for (MfIface f : companions()) {
        if (iid == MfObjectTable::iid(f)) return f;
    }
    return std::nullopt;
}

u64 MfTransformObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::Transform) return call_transform(slot, m);
    return call_companion(iface, slot, m);
}

void MfTransformObject::write_output_buffer(Marshaler& m, const MftOutputBuffer& b) const {
    const bool is64 = m.cpu_is_64bit();
    (void)m.write_u32(b.at + (is64 ? 16 : 8), b.status);
    (void)m.write_ptr(b.at + (is64 ? 24 : 12), b.events);
}

u64 MfTransformObject::call_transform(u32 slot, Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u32 stream = m.arg32(1);
    if (slot >= kGetStreamLimits && slot <= kGetStreamIDs) {
        if (auto r = call_stream_shape(slot, m)) return *r;
    }
    if (slot == kDeleteInputStream || slot == kAddInputStreams) {
        if (auto r = call_stream_shape(slot, m)) return *r;
    }
    switch (slot) {
        case kGetStreamLimits: {
            // GetStreamLimits(pdwInputMinimum, pdwInputMaximum, pdwOutputMinimum, pdwOutputMaximum):
            // one input and one output stream, fixed ("GetStreamLimits -> 00000000 in=1..1 out=1..1").
            for (usize i = 1; i <= 4; ++i)
                if (m.arg_ptr(i) == 0) return kEPointer;
            for (usize i = 1; i <= 4; ++i) (void)m.write_u32(m.arg_ptr(i), 1);
            return kSOk;
        }
        case kGetStreamCount:
            if (m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(1), 1);
            (void)m.write_u32(m.arg_ptr(2), 1);
            return kSOk;
        case kGetStreamIDs:  // fixed stream count with ids 0: E_NOTIMPL (Learn; "GetStreamIDs -> 80004001")
        case kDeleteInputStream:
        case kAddInputStreams:
            return kENotImpl;
        case kGetInputStreamInfo: {
            if (stream != 0) return kMfEInvalidStreamNumber;
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return kEPointer;
            MftInputStreamInfo info;
            const u32 hr = get_input_stream_info(m, info);
            if (hr != kSOk) return hr;
            (void)m.write_u64(out, static_cast<u64>(info.max_latency));
            (void)m.write_u32(out + 8, info.flags);
            (void)m.write_u32(out + 12, info.size);
            (void)m.write_u32(out + 16, info.lookahead);
            (void)m.write_u32(out + 20, info.alignment);
            return kSOk;
        }
        case kGetOutputStreamInfo: {
            if (stream != 0) return kMfEInvalidStreamNumber;
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return kEPointer;
            MftOutputStreamInfo info;
            const u32 hr = get_output_stream_info(m, info);
            if (hr != kSOk) return hr;
            (void)m.write_u32(out, info.flags);
            (void)m.write_u32(out + 4, info.size);
            (void)m.write_u32(out + 8, info.alignment);
            return kSOk;
        }
        case kGetAttributes:
            if (m.arg_ptr(1) == 0) return kEPointer;
            return get_attributes(m, m.arg_ptr(1));
        case kGetInputStreamAttributes:
            // "GetInputStreamAttributes(0) count -> 80004001 0" (both video decoders).
            return kENotImpl;
        case kGetOutputStreamAttributes:
            if (stream != 0) return kMfEInvalidStreamNumber;
            if (m.arg_ptr(2) == 0) return kEPointer;
            return get_output_stream_attributes(m, m.arg_ptr(2));
        case kGetInputAvailableType:
        case kGetOutputAvailableType:
            if (stream != 0) return kMfEInvalidStreamNumber;
            if (m.arg_ptr(3) == 0) return kEPointer;
            return get_available_type(m, slot == kGetInputAvailableType, m.arg32(2), m.arg_ptr(3));
        case kSetInputType:
        case kSetOutputType:
            if (stream != 0) return kMfEInvalidStreamNumber;
            return set_type(m, slot == kSetInputType, m.arg_ptr(2), m.arg32(3));
        case kGetInputCurrentType:
        case kGetOutputCurrentType:
            if (stream != 0) return kMfEInvalidStreamNumber;
            if (m.arg_ptr(2) == 0) return kEPointer;
            return get_current_type(m, slot == kGetInputCurrentType, m.arg_ptr(2));
        case kGetInputStatus:
            if (stream != 0) return kMfEInvalidStreamNumber;
            if (m.arg_ptr(2) == 0) return kEPointer;
            return get_input_status(m, m.arg_ptr(2));
        case kGetOutputStatus:
            if (m.arg_ptr(1) == 0) return kEPointer;
            return get_output_status(m, m.arg_ptr(1));
        case kSetOutputBounds:
            return set_output_bounds(mft_arg_i64(m, 1), mft_arg_i64(m, is64 ? 2 : 3));
        case kProcessEvent:
            if (stream != 0) return kMfEInvalidStreamNumber;
            return process_event(m, m.arg_ptr(2));
        case kProcessMessage:
            // ProcessMessage(MFT_MESSAGE_TYPE, ULONG_PTR): the param is pointer sized.
            return process_message(m, m.arg32(1), is64 ? m.arg(2) : (m.arg(2) & 0xFFFFFFFFu));
        case kProcessInput:
            if (stream != 0) return kMfEInvalidStreamNumber;
            return process_input(m, m.arg_ptr(2), m.arg32(3));
        case kProcessOutput: {
            const u32 flags = m.arg32(1);
            const u32 count = m.arg32(2);
            const GuestAddr buffers = m.arg_ptr(3);
            const GuestAddr status = m.arg_ptr(4);
            if (count != 1) return kEInvalidArg;
            if (buffers == 0) return kEPointer;
            MftOutputBuffer b;
            b.at = buffers;
            b.stream_id = m.read_u32(buffers).value_or(0);
            b.sample = static_cast<GuestAddr>(m.read_ptr(buffers + (is64 ? 8 : 4)).value_or(0));
            b.status = m.read_u32(buffers + (is64 ? 16 : 8)).value_or(0);
            b.events = static_cast<GuestAddr>(m.read_ptr(buffers + (is64 ? 24 : 12)).value_or(0));
            return process_output(m, flags, b, status);
        }
        default:
            return kENotImpl;
    }
}

}  // namespace vitreo::winapi::mft
