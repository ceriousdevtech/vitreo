// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_source_reader.hpp
/// @brief the Source Reader (IMFSourceReader / IMFSourceReaderEx),
/// synchronous and asynchronous, over any MfReaderSource.
///
/// Contract sources: Learn IMFSourceReader (every method), IMFSourceReaderEx,
/// IMFSourceReaderCallback / IMFSourceReaderCallback2, "Source Reader",
/// "Using the Source Reader to Process Media Data", "Using the Source Reader
/// in Asynchronous Mode", "Source Reader Attributes", MF_SOURCE_READER_*
/// and MF_READWRITE_* (mfreadwrite.h), MF_SOURCE_READER_FLAG /
/// MF_SOURCE_READER_CONTROL_FLAG; every rule Learn leaves open from
/// tests/oracle_data/mf_reader_probe{64,32}.expected and
/// mf_m5_source_probe{64,32}.expected "== Reader more" / "== Reader async
/// more". Each rule cites its row in the .cpp.
///
/// Threading: synchronous ReadSample runs the pump on the calling guest
/// thread; asynchronous requests run it on a MFASYNC_CALLBACK_QUEUE_STANDARD
/// worker and call the callback there, never inside ReadSample. The source's
/// events arrive on its serial queue and only touch the data under m_mutex.
/// The pump mutex serializes every use of the transform chains; no MF lock is
/// held across a guest call other than the pump mutex, which only the
/// reader's own methods take.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfreadwrite/mf_reader_source.hpp"
#include "winapi/media/mfreadwrite/mf_reader_stream.hpp"
#include "winapi/media/mft/mft_d3d_output.hpp"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline mfreadwrite {

class MfSourceReaderObject final : public MfObject, public std::enable_shared_from_this<MfSourceReaderObject> {
public:
    static constexpr MfKind kKind = MfKind::SourceReader;

    /// The reader over @p source. @p attributes (0: none) is read once
    /// (unknown attributes ignored). @p owns_source: the reader made the
    /// source (FromURL / FromByteStream) and shuts it down on release even
    /// with DISCONNECT_MEDIASOURCE_ON_SHUTDOWN (Learn). Writes the
    /// IMFSourceReaderEx cell to @p out_reader (0 on failure).
    [[nodiscard]] static u32 create(MfPlatManager& mgr, Marshaler& m, std::shared_ptr<MfReaderSource> source,
                                    GuestAddr attributes, bool owns_source, GuestAddr& out_reader);

    MfSourceReaderObject(MfPlatManager& mgr, std::shared_ptr<MfReaderSource> source);
    ~MfSourceReaderObject() override;
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // ---- host API (the slots call these; tests use them too) ------------------
    [[nodiscard]] u32 get_stream_selection(u32 index, bool& selected);
    [[nodiscard]] u32 set_stream_selection(Marshaler& m, u32 index, bool selected);
    [[nodiscard]] u32 get_native_type(Marshaler& m, u32 index, u32 type_index, GuestAddr& out);
    [[nodiscard]] u32 get_current_type(Marshaler& m, u32 index, GuestAddr& out);
    [[nodiscard]] u32 set_current_type(Marshaler& m, u32 index, GuestAddr type);
    [[nodiscard]] u32 set_position(Marshaler& m, const MfGuid& format, const MfAttributeStore::Item& at);
    struct ReadResult {
        u32 hr{0};
        u32 stream{0};
        u32 flags{0};
        i64 time{0};
        GuestAddr sample{0};  ///< one reference for the caller
        bool wrote_stream{false};
    };
    /// Synchronous ReadSample.
    [[nodiscard]] ReadResult read_sample(Marshaler& m, u32 index, u32 control);
    [[nodiscard]] u32 flush(Marshaler& m, u32 index);
    /// GetTransformForStream: the listed transform @p n of @p index.
    [[nodiscard]] u32 transform_for_stream(Marshaler& m, u32 index, u32 n, MfGuid& category, GuestAddr& transform);
    [[nodiscard]] bool async_mode() const { return m_callback != 0; }

private:
    struct AsyncRequest {
        u32 index{0};
        u32 control{0};
        u64 generation{0};
    };

    // ---- creation -------------------------------------------------------------------
    [[nodiscard]] u32 init(Marshaler& m, GuestAddr attributes, bool owns_source);

    // ---- stream addressing ------------------------------------------------------------
    /// Resolves a stream index (FIRST_VIDEO / FIRST_AUDIO / an index);
    /// nullptr for anything else.
    [[nodiscard]] MfReaderStream* stream_at(u32 index);

    // ---- the pump (m_pump held) ---------------------------------------------------------
    [[nodiscard]] ReadResult read_locked(Marshaler& m, u32 index, u32 control);
    /// Feeds @p s one unit of work: a queued source sample through the
    /// chain, the drain at the end of the stream, or a source request and a
    /// wait for its answer. False when nothing could be done (error).
    [[nodiscard]] bool step(Marshaler& m, MfReaderStream& s, u32& error);
    [[nodiscard]] u32 ensure_started(Marshaler& m);
    void push_output(MfReaderStream& s, MfReaderOutput o);
    void reset_stream_data(Marshaler& m, MfReaderStream& s, bool keep_requests);

    // ---- chain (mf_reader_chain.cpp) ---------------------------------------------------------------
    friend u32 mf_reader_set_current_type(MfSourceReaderObject& r, Marshaler& m, MfReaderStream& s, GuestAddr type);
    friend u32 mf_reader_add_transform(MfSourceReaderObject& r, Marshaler& m, MfReaderStream& s, GuestAddr unk);
    /// Starts a chain node (NOTIFY_BEGIN_STREAMING / START_OF_STREAM) after
    /// the attributes the reader sets on its video transforms.
    void start_node(Marshaler& m, MfReaderStream& s, MfReaderNode& n);
    /// DISABLE_DXVA with a device manager: a system-memory NV12 / P010
    /// output of the last chain node becomes a sample over a texture of the
    /// reader's own on the manager's device (mf_m7_reader_decoder_probe
    /// "D3D_MANAGER+DISABLE_DXVA ... first sample: format=103 192x144
    /// array=1 usage=0 bind=0x400"); @p sample is replaced (its reference
    /// released). Other outputs are left alone.
    [[nodiscard]] u32 dxva_off_copy(Marshaler& m, MfReaderStream& s, GuestAddr& sample);
    [[nodiscard]] u32 chain_feed(Marshaler& m, MfReaderStream& s, GuestAddr sample);
    [[nodiscard]] u32 chain_pull(Marshaler& m, MfReaderStream& s, usize from);
    [[nodiscard]] u32 chain_drain(Marshaler& m, MfReaderStream& s);
    void chain_flush(Marshaler& m, MfReaderStream& s);
    void chain_release(Marshaler& m, MfReaderStream& s);
    /// Output stream info, sample allocation and one ProcessOutput of node
    /// @p k. @p sample receives the output (one reference) on S_OK.
    [[nodiscard]] u32 node_output(Marshaler& m, MfReaderStream& s, usize k, GuestAddr& sample, u32& status);
    /// The stream change of node @p k: its new output type, then the
    /// downstream node's input. Sets s.type_changed.
    [[nodiscard]] u32 node_renegotiate(Marshaler& m, MfReaderStream& s, usize k);
    [[nodiscard]] GuestAddr new_type(Marshaler& m, const std::vector<MfAttributeStore::Item>& items);
    [[nodiscard]] GuestAddr copy_type(Marshaler& m, GuestAddr type);

    // ---- source events (any thread, m_mutex) -------------------------------------------------------------
    void on_source_event(Marshaler& m, const MfReaderSourceEvent& e);

    // ---- async ----------------------------------------------------------------------------------
    [[nodiscard]] u32 async_read(Marshaler& m, u32 index, u32 control);
    [[nodiscard]] u32 async_flush(Marshaler& m, u32 index);
    void schedule_worker(Marshaler& m);
    void run_worker(Marshaler& m);
    void callback_on_read(Marshaler& m, const ReadResult& r);
    void callback_on_flush(Marshaler& m, u32 index);

    // ---- slots ------------------------------------------------------------------------------------------------------------
    [[nodiscard]] u64 slot_read_sample(Marshaler& m);
    [[nodiscard]] u64 slot_service(Marshaler& m);
    [[nodiscard]] u64 slot_presentation_attribute(Marshaler& m);

    /// @p release_source false: a failed creation leaves the source as it was.
    void teardown(Marshaler& m, bool release_source = true);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    std::shared_ptr<MfReaderSource> m_source;
    std::vector<MfReaderStream> m_streams;
    GuestAddr m_pd{0};  ///< the presentation descriptor the reader started from (reference)

    // creation attributes (Learn "Source Reader Attributes")
    bool m_owns_source{false};
    bool m_disconnect{false};
    bool m_disable_converters{false};
    bool m_video_processing{false};
    bool m_advanced_video_processing{false};
    bool m_hardware_transforms{false};
    bool m_disable_dxva{false};
    bool m_low_latency{false};
    GuestAddr m_d3d_manager{0};  ///< IUnknown, one reference
    /// DISABLE_DXVA's texture copies (attached to m_d3d_manager on first use).
    std::shared_ptr<MftD3DOutput> m_copy_out;
    GuestAddr m_callback{0};      ///< IMFSourceReaderCallback, one reference
    GuestAddr m_callback2{0};     ///< IMFSourceReaderCallback2 (QI result), one reference

    std::mutex m_pump;  ///< serializes the chains and the outputs
    std::mutex m_mutex; ///< source-side stream data, state below
    std::condition_variable m_cv;
    bool m_started{false};
    bool m_shut{false};
    u32 m_source_status{0};  ///< a failed MESourceStarted / MESourceSeeked / MEError
    u32 m_sticky{0};         ///< Learn MF_SOURCE_READERF_ERROR: later calls fail with it
    i64 m_position{0};
    u64 m_out_seq{0};
    bool m_restart{false};  ///< a stream was selected after the start: restart with the new selection

    // async state (m_mutex)
    std::deque<AsyncRequest> m_requests;
    bool m_worker_running{false};
    u64 m_generation{0};          ///< bumped by Flush: older requests are dropped
    std::deque<u32> m_flush_pending;  ///< OnFlush owed, in order
    u32 m_pending_reads{0};
};

/// The reader's half of IMFSourceReader::SetCurrentMediaType for one stream
/// (mf_reader_chain.cpp): native match, decoder, converters, video
/// processor; the HRESULT the method returns.
[[nodiscard]] u32 mf_reader_set_current_type(MfSourceReaderObject& r, Marshaler& m, MfReaderStream& s, GuestAddr type);
/// IMFSourceReaderEx::AddTransformForStream.
[[nodiscard]] u32 mf_reader_add_transform(MfSourceReaderObject& r, Marshaler& m, MfReaderStream& s, GuestAddr unk);

}  // namespace vitreo::winapi::mfreadwrite
