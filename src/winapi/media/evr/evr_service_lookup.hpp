// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_service_lookup.hpp
/// @brief The EVR's IMFTopologyServiceLookup: the object the
/// EVR media sink hands its mixer and presenter in
/// IMFTopologyServiceLookupClient::InitServicePointers.
///
/// Contract sources: Learn IMFTopologyServiceLookup::LookupService (Type is
/// ignored; dwIndex reserved, must be zero; *pnObjects at least 1 and not
/// changed on output; on success each array member is a valid pointer or
/// NULL, on failure every member NULL; MF_E_NOTACCEPTING outside
/// InitServicePointers; which objects are queried: presenter +
/// MR_VIDEO_RENDER_SERVICE = the EVR (IMediaEventSink, IMFClock when the
/// EVR has a clock, then IMFTimer / IMFPresentationClock), presenter +
/// MR_VIDEO_MIXER_SERVICE = the mixer (IMFTransform, IMFVideoDeviceID),
/// mixer + MR_VIDEO_RENDER_SERVICE = the presenter and the EVR; any other
/// service MF_E_UNSUPPORTED_SERVICE), and the rows of
/// mf_m6_session_probe{64,32}.expected == EVR plugins ("plugins presenter
/// ... call: LookupService(...)", "plugins mixer ... call:
/// LookupService(...)"): ALL works as GLOBAL, index 1 E_INVALIDARG, n=0
/// E_INVALIDARG, presenter RENDER IMFClock 80004002 before
/// SetPresentationClock and 00000000 after, RENDER IMFTransform /
/// IMFVideoRenderer / IMFMediaSink 80004002,
/// MR_VIDEO_ACCELERATION_SERVICE IDirect3DDeviceManager9 c00d36ba, mixer
/// RENDER IMFVideoPresenter 00000000 and IMFClock 80004002 (the mixer is
/// never handed the clock, also after SetPresentationClock). The mixer
/// gets the presenter pointer the EVR holds (no QueryInterface: a probe
/// presenter logs none while the default mixer looks it up) and the EVR's
/// IMediaEventSink; the presenter gets the mixer by MFGetService first and
/// QueryInterface second (recorded "plugins mixer initialize call: QI(mixer)
/// IID_IMFGetService, GetService(MR_VIDEO_MIXER_SERVICE,IID_IMFTransform)
/// 80004002, QI(mixer) IID_IMFTransform").
/// Not recorded: ppvObjects / pnObjects NULL (E_POINTER, COM's rule for a
/// NULL out parameter).
///
/// Threading: the host opens the lookup for one caller around its
/// InitServicePointers call and closes it after; the state is guarded by
/// one mutex and guest QueryInterface calls are made without it.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <memory>
#include <mutex>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

class EvrServiceLookup final : public MfObject {
public:
    enum class Caller { Presenter, Mixer };
    /// What the EVR answers while the lookup is open. Cells are borrowed:
    /// the host keeps them alive until close().
    struct Objects {
        GuestAddr mixer{0};       ///< the mixer's IMFTransform (presenter + MIXER)
        GuestAddr presenter{0};   ///< the presenter (mixer + RENDER, queried first)
        GuestAddr event_sink{0};  ///< the EVR's IMediaEventSink (RENDER)
        GuestAddr clock{0};       ///< the presentation clock, 0 before SetPresentationClock
    };

    explicit EvrServiceLookup(MfRuntime& rt) : m_rt(rt) {}
    /// A new lookup object and its IMFTopologyServiceLookup cell (one reference).
    [[nodiscard]] static GuestAddr create(MfPlatManager& mgr, Marshaler& m, std::shared_ptr<EvrServiceLookup>& out);

    /// LookupService answers for @p caller until close() (Learn: only
    /// inside InitServicePointers).
    void open(Caller caller, const Objects& objects);
    void close();

    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    [[nodiscard]] u32 lookup(Marshaler& m);
    MfRuntime& m_rt;
    std::mutex m_mu;
    bool m_open{false};
    Caller m_caller{Caller::Presenter};
    Objects m_objects;
};

}  // namespace vitreo::winapi::evr
