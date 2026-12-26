// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_dmo_face.hpp
/// @brief The IMediaObject (DirectX Media Object, mediaobj.h) face of a
/// converter MFT, written once over a host interface: the argument rules and
/// structure layouts every DMO shares, the object's own decisions behind
/// MftDmoHost.
///
/// Contract sources: Learn "IMediaObject interface" and each method page
/// (DMO_E_INVALIDSTREAMINDEX for a stream other than 0, DMO_E_NO_MORE_ITEMS
/// past a type list, a NULL DMO_MEDIA_TYPE* to GetInputType / GetOutputType
/// only checks the index, DMO_E_TYPE_NOT_SET before a type, DMO_SET_TYPEF_
/// TEST_ONLY / _CLEAR, DMO_E_NOTACCEPTING while an input is held, S_FALSE
/// from ProcessOutput when nothing is produced, Lock), "IMediaBuffer
/// interface" (GetBufferAndLength, GetMaxLength, SetLength); mediaobj.h
/// (vtable; DMO_OUTPUT_DATA_BUFFER {IMediaBuffer*; DWORD dwStatus;
/// REFERENCE_TIME rtTimestamp, rtTimelength}: x64 0/8/16/24, x86 0/4/8/16);
/// mediaerr.h (DMO_E_*). The recorded rows of the converter probe
/// ("== CC DMO", "== Resampler DMO") fix the values Learn leaves open:
/// GetInputMaxLatency / SetInputMaxLatency E_NOTIMPL with the out value
/// untouched; AllocateStreamingResources, FreeStreamingResources and Lock
/// (balanced or not) S_OK; GetStreamCount 1 / 1; Get*StreamInfo flags 0.
///
/// Threading: the face's own lock guards only the held buffer; IMediaBuffer
/// calls are guest calls made with no lock held (the host's hooks take and
/// release their own lock).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline mft {

class MftDmoHost {
public:
    virtual ~MftDmoHost() = default;
    /// GetInputType / GetOutputType's list as it stands, or a DMO HRESULT
    /// (DMO_E_TYPE_NOT_SET for an output list that needs the input type).
    [[nodiscard]] virtual u32 dmo_types(bool input, std::vector<mfconv::AmMediaType>& out) = 0;
    /// The current type: S_OK, DMO_E_TYPE_NOT_SET or a conversion failure.
    [[nodiscard]] virtual u32 dmo_current(bool input, mfconv::AmMediaType& out) = 0;
    /// Set (or with @p test_only check) a type; DMO HRESULTs.
    [[nodiscard]] virtual u32 dmo_set_type(Marshaler& m, bool input, const mfconv::AmMediaType& am, bool test_only) = 0;
    virtual void dmo_clear_type(bool input) = 0;
    /// Get*SizeInfo: DMO_E_TYPE_NOT_SET when the type is missing.
    [[nodiscard]] virtual u32 dmo_size_info(bool input, u32& size, u32& lookahead, u32& alignment) = 0;
    /// Both types set (ProcessInput / ProcessOutput need them).
    [[nodiscard]] virtual bool dmo_configured() = 0;
    [[nodiscard]] virtual bool dmo_accepting() = 0;
    /// Takes one input payload (DMO_INPUT_DATA_BUFFERF_* in @p flags).
    [[nodiscard]] virtual u32 dmo_input(Marshaler& m, std::vector<u8> bytes, u32 flags, i64 time, i64 length) = 0;
    struct Output {
        std::vector<u8> bytes;
        u32 status{0};  ///< DMO_OUTPUT_DATA_BUFFERF_*
        i64 time{0}, length{0};
        /// S_OK writing dwStatus only: no data, no SetLength, the times untouched
        /// (a buffer with no room for one unit: INCOMPLETE).
        bool status_only{false};
        /// A failure that leaves dwStatus untouched (otherwise it gets @p status).
        bool leave_status{false};
        /// The input the face holds (dmo_holds_input_buffer) is spent.
        bool consumed{false};
    };
    /// Produces the next output into at most @p room bytes: S_OK with @p out,
    /// S_FALSE when nothing is due (the host releases a spent input).
    [[nodiscard]] virtual u32 dmo_output(Marshaler& m, u32 room, Output& out) = 0;
    /// The S_OK output of dmo_output could not be written: put it back.
    virtual void dmo_output_undo() {}
    /// Whether an output is due (DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE for a NULL pBuffer).
    [[nodiscard]] virtual bool dmo_output_due() = 0;
    virtual void dmo_flush() = 0;
    virtual void dmo_discontinuity() = 0;
    /// Learn IMediaObject::ProcessInput: a DMO may keep a reference on the
    /// IMediaBuffer until it has used the data. True: the face AddRefs it and
    /// releases it when an output reports it consumed, on Flush or release_held.
    [[nodiscard]] virtual bool dmo_holds_input_buffer() const { return false; }
};

class MftDmoFace {
public:
    MftDmoFace(MfRuntime& rt, MftDmoHost& host) : m_rt(rt), m_host(host) {}
    /// IMediaObject slots 3..23.
    [[nodiscard]] u64 call(u32 slot, Marshaler& m);
    /// The object's final release: the held input buffer's reference goes.
    void release_held(Marshaler& m);

private:
    [[nodiscard]] u32 process_input(Marshaler& m);
    [[nodiscard]] u32 process_output(Marshaler& m);
    [[nodiscard]] GuestAddr take_held();
    void release(Marshaler& m, GuestAddr buffer);
    MfRuntime& m_rt;
    MftDmoHost& m_host;
    std::mutex m_mu;           ///< guards m_held_buffer only
    GuestAddr m_held_buffer{0};  ///< the IMediaBuffer ProcessInput holds (with its reference)
};

}  // namespace vitreo::winapi::mft
