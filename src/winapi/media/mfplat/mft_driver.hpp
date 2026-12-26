// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_driver.hpp
/// @brief The host side of driving any guest-reachable IMFTransform for the
/// Source Reader (M5) and the Media Session (M6): synchronous MFTs by direct
/// calls, asynchronous MFTs (Learn "Asynchronous MFTs") through their event
/// generator, with the NeedInput / HaveOutput credits the contract requires.
///
/// Contract sources: Learn "Asynchronous MFTs" (unlocking with
/// MF_TRANSFORM_ASYNC_UNLOCK; one ProcessInput per METransformNeedInput, one
/// ProcessOutput per METransformHaveOutput; drain, flush, marker and end of
/// stream messages; IMFShutdown), Learn MFT_MESSAGE_SET_D3D_MANAGER, Learn IMFAsyncCallback (GetParameters may
/// return E_NOTIMPL for the default behaviour), mftransform.h (IMFTransform
/// slots, MFT_MESSAGE_TYPE), mfobjects.h (MediaEventType 601-605,
/// IMFMediaEventGenerator / IMFMediaEvent slots), mfapi.h
/// (MF_EVENT_MFT_INPUT_STREAM_ID, MF_EVENT_MFT_CONTEXT), mferror.h.
///
/// Threading: IMFAsyncCallback::Invoke arrives on the guest thread the MFT's
/// event queue uses. Credits are counted under one mutex with one condition
/// variable; no lock is held across a guest call and the listener runs
/// outside the mutex. Every guest call on the driver's interfaces is counted
/// in flight, so shutdown() on another thread never releases an interface a
/// call is still using.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mft_messages.hpp"

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>

namespace vitreo::winapi::inline mfplat {

/// An IMFAsyncCallback the guest (an MFT's event queue) can call.
class MfHostCallbackObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::HostCallback;
    explicit MfHostCallbackObject(std::function<void(Marshaler&, GuestAddr result)> on_invoke)
        : m_on_invoke(std::move(on_invoke)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    /// GetParameters -> E_NOTIMPL (Learn: default queue and flags);
    /// Invoke -> on_invoke(result), S_OK.
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    std::function<void(Marshaler&, GuestAddr)> m_on_invoke;
};

struct MftDriverEvent {
    enum Kind { NeedInput, HaveOutput, DrainComplete, Marker, InputStreamStateChanged, Error } kind{NeedInput};
    u32 stream_id{0};
    u64 context{0};
    u32 status{0};
};

/// MFT_MESSAGE_TYPE is declared in mft_messages.hpp.
/// MediaEventType (mfobjects.h).
inline constexpr u32 kMETransformNeedInput = 601;
inline constexpr u32 kMETransformHaveOutput = 602;
inline constexpr u32 kMETransformDrainComplete = 603;
inline constexpr u32 kMETransformMarker = 604;
inline constexpr u32 kMETransformInputStreamStateChanged = 605;

class MftDriver : public std::enable_shared_from_this<MftDriver> {
public:
    /// AddRefs @p transform; reads GetAttributes / MF_TRANSFORM_ASYNC; when
    /// TRUE sets MF_TRANSFORM_ASYNC_UNLOCK and QIs IMFMediaEventGenerator and
    /// IMFShutdown (absence of either: E_NOINTERFACE, nothing kept).
    /// @p hr receives the failure when the result is null.
    [[nodiscard]] static std::shared_ptr<MftDriver> attach(MfRuntime& rt, Marshaler& m, GuestAddr transform, u32& hr);
    ~MftDriver();

    [[nodiscard]] bool is_async() const { return m_async; }
    /// Called for every event, outside the driver mutex, on the event's thread.
    void set_listener(std::function<void(const MftDriverEvent&)> f);
    /// The same, with the event thread's Marshaler (the Media Session
    /// re-posts the event to its serial queue).
    void set_listener(std::function<void(Marshaler&, const MftDriverEvent&)> f);

    /// MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, MFT_MESSAGE_NOTIFY_START_OF_STREAM,
    /// and for an async MFT the first BeginGetEvent.
    [[nodiscard]] u32 start(Marshaler& m);
    /// The Media Session's order (mf_transform_protocol.hpp): BEGIN_STREAMING
    /// once the topology is resolved, START_OF_STREAM before the first pull
    /// after each Start (an async MFT's first BeginGetEvent with the first
    /// one), FLUSH alone at Stop / seek.
    [[nodiscard]] u32 begin_streaming(Marshaler& m);
    [[nodiscard]] u32 start_of_stream(Marshaler& m);
    [[nodiscard]] u32 flush_only(Marshaler& m);
    /// Async: needs a NeedInput credit for @p stream_id, else
    /// MF_E_NOTACCEPTING without calling the MFT.
    [[nodiscard]] u32 process_input(Marshaler& m, u32 stream_id, GuestAddr sample);
    /// Async: needs a HaveOutput credit, else MF_E_TRANSFORM_NEED_MORE_INPUT
    /// (the synchronous meaning: nothing to deliver yet) without calling the MFT.
    [[nodiscard]] u32 process_output(Marshaler& m, u32 flags, u32 count, GuestAddr buffers, GuestAddr status);
    /// MFT_MESSAGE_COMMAND_DRAIN. Async: waits for METransformDrainComplete
    /// (HRESULT_FROM_WIN32(ERROR_TIMEOUT) after @p timeout_ms), then sends
    /// MFT_MESSAGE_NOTIFY_START_OF_STREAM so input can resume.
    [[nodiscard]] u32 drain(Marshaler& m, u32 timeout_ms);
    /// MFT_MESSAGE_COMMAND_FLUSH, both credits zeroed, then
    /// MFT_MESSAGE_NOTIFY_START_OF_STREAM.
    [[nodiscard]] u32 flush(Marshaler& m);
    /// MFT_MESSAGE_COMMAND_MARKER with @p context.
    [[nodiscard]] u32 marker(Marshaler& m, u64 context);
    /// MFT_MESSAGE_NOTIFY_END_OF_STREAM; the stream's input credits end.
    [[nodiscard]] u32 end_of_stream(Marshaler& m, u32 stream_id);
    /// IMFTransform::ProcessMessage(@p type, @p param) for any MFT_MESSAGE_TYPE
    /// (MF_E_SHUTDOWN after shutdown()). @p param is the message's ULONG_PTR
    /// (truncated to 32 bits for an x86 MFT by the call itself). The typed
    /// calls above also keep the driver's credits; this one does not.
    [[nodiscard]] u32 process_message(Marshaler& m, u32 type, u64 param);
    /// MFT_MESSAGE_SET_D3D_MANAGER: @p manager is the guest IUnknown of an
    /// IDirect3DDeviceManager9 or IMFDXGIDeviceManager, or 0 to clear it
    /// (Learn MFT_MESSAGE_SET_D3D_MANAGER). The MFT keeps its own reference.
    [[nodiscard]] u32 set_d3d_manager(Marshaler& m, GuestAddr manager);
    /// MFT_MESSAGE_NOTIFY_END_STREAMING.
    [[nodiscard]] u32 notify_end_streaming(Marshaler& m);
    /// True when a credit or an unconsumed event is pending (waits up to @p timeout_ms).
    [[nodiscard]] bool wait_for_work(u32 timeout_ms);
    [[nodiscard]] u32 input_credits(u32 stream_id) const;
    [[nodiscard]] u32 output_credits() const;
    [[nodiscard]] u64 events_seen() const;
    /// IMFShutdown::Shutdown (async) and every reference released; idempotent.
    void shutdown(Marshaler& m);

private:
    explicit MftDriver(MfRuntime& rt) : m_rt(rt) {}
    struct Held {
        GuestAddr transform{0}, generator{0}, shutdown_iface{0}, callback{0};
    };
    class CallScope;
    /// Marks the end of a guest call begun under m_mutex (m_in_flight was
    /// incremented with m_shut false). The last call to finish after
    /// shutdown() releases the interfaces shutdown() left for it.
    void leave(Marshaler& m);
    void release_held(Marshaler& m, const Held& h);
    [[nodiscard]] u32 arm(Marshaler& m);
    void on_invoke(Marshaler& m, GuestAddr result);

    MfRuntime& m_rt;
    bool m_async{false};
    GuestAddr m_transform{0};
    GuestAddr m_generator{0};
    GuestAddr m_shutdown_iface{0};
    GuestAddr m_callback{0};

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::map<u32, u32> m_input_credits;
    u32 m_output_credits{0};
    u64 m_events{0};
    u64 m_events_consumed{0};
    bool m_drain_complete{false};
    bool m_armed{false};
    bool m_shut{false};
    bool m_error{false};
    /// Guest calls running on the driver's interfaces. shutdown() never waits
    /// for them (they may be the caller): it leaves the interfaces in
    /// m_retired and the last call out releases them.
    u32 m_in_flight{0};
    bool m_retire_pending{false};
    Held m_retired;
    std::function<void(const MftDriverEvent&)> m_listener;
    std::function<void(Marshaler&, const MftDriverEvent&)> m_listener_m;
};

} // namespace vitreo::winapi::mfplat
