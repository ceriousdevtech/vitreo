// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_byte_source.hpp
/// @brief the demuxers' media::IByteSource over an IMFByteStream, Vitreo's
/// own (direct C++ calls, no vtable round trip) or a guest-implemented one
/// (through MfRuntime::call).
///
/// Contract sources: Learn IMFByteStream (GetCapabilities, GetLength,
/// SetCurrentPosition, BeginRead / EndRead, Close), MFBYTESTREAM_* bits
/// (mfobjects.h); what the in-box handlers do with a guest stream from
/// tests/oracle_data/mf_m5_source_probe{64,32}.expected "== Resolver byte
/// streams" ("probe stream ..." rows):
///  - guest streams are read with BeginRead / EndRead, never Read, after a
///    SetCurrentPosition to the offset wanted;
///  - a short read is not repeated: with a stream that returns one byte per
///    read the in-box handlers fail resolution after one BeginRead per
///    request ("1-byte reads ... -> c00d36c4 ... BR(0,16) ER setpos(0) caps
///    seek(0,0) BR(0,1024) ER close"), so the demuxer sees what one read
///    returned;
///  - a stream without MFBYTESTREAM_IS_SEEKABLE is reported through
///    seekable() (the resolver refuses it, MF_E_BYTESTREAM_NOT_SEEKABLE);
///  - a failing GetLength is an unknown length (nullopt) and its HRESULT is
///    kept for the MF layer (last_hr()).
///
/// Threading: every call runs on a guest thread (a source's serial work
/// queue, the resolver's queue, or the caller's thread) with the Marshaler
/// of that thread bound by a Binding; reads of a guest stream wait on that
/// thread for the IMFAsyncCallback the stream invokes. No MF lock is held
/// across a guest call or the wait.

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/demuxer.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_byte_stream.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <atomic>
#include <mutex>
#include <optional>

namespace vitreo::winapi::inline mfsrc {

class MfByteSource final : public vitreo::media::IByteSource {
public:
    /// Takes one reference on @p byte_stream and reads its capabilities,
    /// length and position (open_hr(): the first failure of GetCapabilities).
    MfByteSource(MfByteStreams& streams, Marshaler& m, GuestAddr byte_stream);
    ~MfByteSource() override;
    MfByteSource(const MfByteSource&) = delete;
    MfByteSource& operator=(const MfByteSource&) = delete;

    /// Binds the calling thread's Marshaler for the IByteSource calls made
    /// inside its scope (the demuxer's reads carry no Marshaler).
    class Binding {
    public:
        Binding(MfByteSource& s, Marshaler& m);
        ~Binding();
        Binding(const Binding&) = delete;
        Binding& operator=(const Binding&) = delete;

    private:
        MfByteSource& m_s;
        Marshaler* m_prev;
    };

    // ---- media::IByteSource
    [[nodiscard]] vitreo::media::DemuxStatus read_at(u64 offset, std::span<u8> out, usize& got) override;
    [[nodiscard]] std::optional<u64> length() override;
    [[nodiscard]] bool seekable() const override;

    /// Releases the reference; @p close_stream: IMFByteStream::Close first
    /// (recorded: a source's Shutdown and a failed resolution close it).
    void close(Marshaler& m, bool close_stream);

    [[nodiscard]] GuestAddr stream() const { return m_bs; }
    [[nodiscard]] bool is_vitreo_stream() const { return static_cast<bool>(m_own); }
    [[nodiscard]] u32 capabilities() const { return m_caps; }
    [[nodiscard]] u32 open_hr() const { return m_open_hr; }
    /// The last failing HRESULT of a byte-stream call (S_OK when none).
    [[nodiscard]] u32 last_hr() const { return m_last_hr.load(); }
    /// The length GetLength reported at open, or the failure.
    [[nodiscard]] u32 length_hr() const { return m_length_hr; }
    /// Number of read requests made on the byte stream (BeginRead for a
    /// guest stream, Read for Vitreo's own).
    [[nodiscard]] u32 reads() const { return m_reads.load(); }
    /// Reads that returned fewer bytes than asked before the end of the
    /// stream (a short read; the demuxers are not given a second read).
    [[nodiscard]] u32 short_reads() const { return m_short_reads.load(); }

private:
    [[nodiscard]] u32 read_guest(Marshaler& m, u64 offset, u32 n, u32& got);
    [[nodiscard]] u32 read_own(Marshaler& m, u64 offset, u32 n, u32& got);
    [[nodiscard]] bool ensure_staging(u32 n);
    void note(u32 hr);

    MfByteStreams& m_streams;
    MfRuntime& m_rt;
    GuestAddr m_bs{0};
    std::shared_ptr<MfByteStreamObject> m_own;
    std::mutex m_mutex;        ///< one reader at a time (never held across a wait)
    Marshaler* m_bound{nullptr};
    u32 m_caps{0};
    u32 m_open_hr{0};
    u32 m_length_hr{0};
    std::optional<u64> m_length;
    u64 m_pos{0};              ///< where the stream's current position is after our calls
    bool m_pos_known{false};
    std::atomic<u32> m_last_hr{0};
    std::atomic<u32> m_reads{0};
    std::atomic<u32> m_short_reads{0};
    GuestAddr m_staging{0};
    u32 m_staging_size{0};
    bool m_closed{false};
};

}  // namespace vitreo::winapi::mfsrc
