// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_media_source.hpp
/// @brief IMFMediaSource(Ex) and IMFMediaStream over the portable demuxers,
/// with IMFGetService, IMFRateSupport, IMFRateControl and IMFSeekInfo.
///
/// Contract sources: Learn IMFMediaSource (Start / Stop / Pause / Shutdown,
/// CreatePresentationDescriptor), IMFMediaSourceEx, IMFMediaStream,
/// "Writing a Custom Media Source" (event order, RequestSample tokens, end of
/// stream, Shutdown), "Media Source Events", IMFRateSupport / IMFRateControl
/// ("Rate Control"), IMFSeekInfo; every value Learn leaves open from
/// tests/oracle_data/mf_m5_source_probe{64,32}.expected "== Source <file>",
/// "== Source state machine", "== Source requests", "== Source services".
///
/// Threading: each source allocates one serial work queue; every Start / Stop
/// / Pause completion, every sample request, every byte-stream read and every
/// event is done on it. No mutex is held across a guest call (byte-stream
/// reads) or while events are queued. Shutdown marks the source and its event
/// queues shut down at once; the byte stream is closed by the last item of
/// the serial queue, after a read in flight.

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/demuxer.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfsrc/mf_byte_source.hpp"
#include "winapi/media/mfsrc/mf_source_types.hpp"

#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline mfsrc {

class MfMediaStreamObject;

class MfMediaSourceObject final : public MfObject, public std::enable_shared_from_this<MfMediaSourceObject> {
public:
    static constexpr MfKind kKind = MfKind::MediaSource;
    enum class State : u8 { Stopped, Started, Paused, Shutdown };

    /// Takes @p demuxer and @p bytes. Writes the new source's primary cell
    /// (IMFMediaSourceEx, one reference) to @p out_cell.
    [[nodiscard]] static u32 create(MfPlatManager& mgr, Marshaler& m, std::unique_ptr<vitreo::media::IDemuxer> demuxer,
                                    std::unique_ptr<MfByteSource> bytes, std::shared_ptr<MfMediaSourceObject>& out,
                                    GuestAddr& out_cell);

    /// The byte-stream handlers' path: parses @p byte_stream as @p kind
    /// (Unknown: by content) and makes the source. The HRESULTs of a failed
    /// open are the recorded ones: an unparsable file
    /// MF_E_UNSUPPORTED_BYTESTREAM_TYPE ("trunc_moov.mp4 resolve ->
    /// c00d36c4"), an unsupported structure E_FAIL ("stz2.mp4 -> 80004005"),
    /// MPEG audio other than Layer III MF_E_UNSUPPORTED_BYTESTREAM_TYPE
    /// ("mp2_48s.mp2 -> c00d36c4"), a byte-stream failure its own HRESULT.
    /// On failure nothing is kept and the stream is not closed (the caller
    /// decides, recorded "stream=closed").
    [[nodiscard]] static u32 open(MfPlatManager& mgr, Marshaler& m, GuestAddr byte_stream, vitreo::media::ContainerKind kind,
                                  std::shared_ptr<MfMediaSourceObject>& out, GuestAddr& out_cell);

    MfMediaSourceObject(MfPlatManager& mgr, std::unique_ptr<vitreo::media::IDemuxer> demuxer, std::unique_ptr<MfByteSource> bytes);
    ~MfMediaSourceObject() override;

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] std::optional<u32> query_forward(Marshaler& m, const MfGuid& iid, GuestAddr riid,
                                                   GuestAddr out) override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // ---- host API (the COM slots and HostReaderSource call these; HRESULTs)
    [[nodiscard]] u32 characteristics(u32& out) const;
    [[nodiscard]] u32 create_presentation_descriptor(Marshaler& m, GuestAddr& out_pd);
    /// @p pd 0: the current selection; @p time_format GUID_NULL = 100 ns.
    [[nodiscard]] u32 start(Marshaler& m, GuestAddr pd, const MfGuid& time_format, const MfAttributeStore::Item& at);
    [[nodiscard]] u32 stop(Marshaler& m);
    [[nodiscard]] u32 pause(Marshaler& m);
    [[nodiscard]] u32 shutdown(Marshaler& m);
    [[nodiscard]] u32 set_rate(Marshaler& m, bool thin, float rate);
    [[nodiscard]] u32 get_rate(bool& thin, float& rate) const;
    [[nodiscard]] u32 slowest_rate(u32 direction, bool thin, float& out) const;
    [[nodiscard]] u32 fastest_rate(u32 direction, bool thin, float& out) const;
    [[nodiscard]] u32 is_rate_supported(bool thin, float rate, float& nearest) const;
    /// IMFSeekInfo::GetNearestKeyFrames: @p at must be VT_I8 100 ns.
    [[nodiscard]] u32 nearest_key_frames(const MfGuid& fmt, const MfAttributeStore::Item& at, i64& prev, i64& next);
    /// The event queue (null after the final release). events_ref() keeps it
    /// alive across a QueueEvent: a host listener may release the last
    /// reference on this object while the event is delivered.
    [[nodiscard]] MfEventQueueObject* events() const { return events_ref().get(); }
    [[nodiscard]] std::shared_ptr<MfEventQueueObject> events_ref() const {
        std::lock_guard<std::mutex> lock(m_queue_mu);
        return m_queue;
    }
    [[nodiscard]] GuestAddr event_queue_cell() const { return m_queue_cell; }
    [[nodiscard]] State state() const;
    [[nodiscard]] const vitreo::media::ContainerInfo& container() const { return m_demux->info(); }
    [[nodiscard]] MfByteSource* byte_source() const { return m_bytes.get(); }
    /// The stream for stream descriptor id @p sd_id (null before its first
    /// selection or after it was deselected).
    [[nodiscard]] std::shared_ptr<MfMediaStreamObject> stream(u32 sd_id) const;

private:
    friend class MfMediaStreamObject;
    struct StreamSlot {
        u32 sd_id{0};
        u32 track{0};
        GuestAddr sd{0};  ///< the stream descriptor (one reference)
        MfSamplePolicy policy;
        std::shared_ptr<MfMediaStreamObject> stream;
        GuestAddr stream_cell{0};  ///< the stream's primary cell, the source's reference
        bool active{false};        ///< selected by the last Start
        bool ended{false};
        bool first_after_start{true};
        bool delivered_any{false};  ///< a sample was delivered since the source was made
        u32 groups{0};  ///< MF samples delivered since the start
        std::optional<vitreo::media::Packet> carry;  ///< read ahead by grouping
        std::deque<GuestAddr> requests;      ///< tokens (0 = NULL), each AddRef'd
    };
    struct StartJob {
        std::vector<std::pair<u32, bool>> selection;  // sd id, selected
        MfAttributeStore::Item at;
    };

    [[nodiscard]] u32 init(Marshaler& m);
    [[nodiscard]] u32 put(Marshaler& m, std::function<void(Marshaler&, MfMediaSourceObject&)> job);
    void run_start(Marshaler& m, const StartJob& job);
    void pump(Marshaler& m);
    /// One MF sample for @p s, or 0 at the end of the stream.
    [[nodiscard]] GuestAddr next_sample(Marshaler& m, StreamSlot& s);
    void queue(Marshaler& m, const std::shared_ptr<MfEventQueueObject>& q, u32 type, u32 status, const MfAttributeStore::Item& value);
    void finish_shutdown(Marshaler& m);
    [[nodiscard]] u32 read_selection(Marshaler& m, GuestAddr pd, std::vector<std::pair<u32, bool>>& out);
    [[nodiscard]] u64 call_source(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_service(Marshaler& m);
    [[nodiscard]] u64 call_rate_support(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_rate_control(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_seek_info(u32 slot, Marshaler& m);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    std::unique_ptr<vitreo::media::IDemuxer> m_demux;
    std::unique_ptr<MfByteSource> m_bytes;
    MfContainerProfile m_profile;
    mutable std::mutex m_mutex;
    State m_state{State::Stopped};
    u32 m_work_queue{0};
    std::shared_ptr<MfEventQueueObject> m_queue;  ///< guarded by m_queue_mu
    mutable std::mutex m_queue_mu;
    GuestAddr m_queue_cell{0};
    std::vector<StreamSlot> m_streams;
    GuestAddr m_pd{0};  ///< the source's own presentation descriptor
    std::shared_ptr<MfAttributeObject> m_source_attrs;
    GuestAddr m_source_attrs_cell{0};
    GuestAddr m_d3d_manager{0};
    i64 m_seek_base{0};  ///< position of the last reposition (100 ns)
    bool m_thin{false};
    float m_rate{1.0f};
    bool m_closed{false};  ///< finish_shutdown ran
};

class MfMediaStreamObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::MediaStream;
    MfMediaStreamObject(MfRuntime& rt, std::weak_ptr<MfMediaSourceObject> source, u32 sd_id, GuestAddr sd,
                        std::shared_ptr<MfEventQueueObject> queue, GuestAddr queue_cell);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u32 request_sample(Marshaler& m, GuestAddr token);
    /// The event queue (null after the final release). events_ref() keeps it
    /// alive across a QueueEvent: a host listener may release the last
    /// reference on this object while the event is delivered.
    [[nodiscard]] MfEventQueueObject* events() const { return events_ref().get(); }
    [[nodiscard]] std::shared_ptr<MfEventQueueObject> events_ref() const {
        std::lock_guard<std::mutex> lock(m_queue_mu);
        return m_queue;
    }
    [[nodiscard]] u32 sd_id() const { return m_sd_id; }
    /// The source released its stream (Shutdown, or deselected and replaced).
    void detach(Marshaler& m);

private:
    friend class MfMediaSourceObject;
    MfRuntime& m_rt;
    std::weak_ptr<MfMediaSourceObject> m_source;
    u32 m_sd_id;
    GuestAddr m_sd;  ///< one reference
    std::shared_ptr<MfEventQueueObject> m_queue;  ///< guarded by m_queue_mu
    mutable std::mutex m_queue_mu;
    GuestAddr m_queue_cell;  ///< one reference
    GuestAddr m_source_cell{0};  ///< a reference on the source while attached (recorded: a stream holds its source)
    mutable std::mutex m_mutex;
    bool m_detached{false};
};

}  // namespace vitreo::winapi::mfsrc
