// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_media_sink.hpp
/// @brief mf.dll's Enhanced Video Renderer media sink (MFCreateVideoRenderer,
/// MFCreateVideoRendererActivate) with its default mixer and default
/// presenter, presenting into the video window through the injected
/// present_video overlay.
///
/// Contract sources: Learn "Enhanced Video Renderer", "EVR Media Type
/// Negotiation", "How to Write an EVR Presenter" (scheduling, repaint,
/// end of stream), "Video Rendering in Media Foundation", IMFVideoRenderer,
/// IMFVideoDisplayControl (each method), IMFVideoMixerControl(2),
/// IMFVideoProcessor, IMFVideoMixerBitmap (MFVideoAlphaBitmap /
/// MFVideoAlphaBitmapParams, evr9.h), IMFVideoPositionMapper,
/// IMFVideoDeviceID, IMFVideoPresenter (MFVP_MESSAGE_TYPE),
/// IMFMediaSinkPreroll, MFCreateVideoRenderer(Activate), the MF_ACTIVATE_*
/// pages; evr.h / evr9.h / mfidl.h (vtables, flags); and the recordings
/// mf_m6_session_probe{64,32}.expected == EVR (winoracle-gpu's desktop),
/// == Sink identity (winoracle, no display device) and == Renderer
/// activate ids:
///  - Sink: characteristics 0x18 (CANNOT_MATCH_CLOCK | CAN_PREROLL); stream
///    0 (the reference stream) plus AddStreamSink 1..15 (16 E_INVALIDARG,
///    twice MF_E_STREAMSINK_EXISTS, RemoveStreamSink(0) E_INVALIDARG, a
///    missing one MF_E_INVALIDSTREAMNUMBER); Shutdown S_OK again and again,
///    then MF_E_SHUTDOWN from the sink's other methods.
///  - Without a display device the default presenter cannot be made:
///    GetStreamSinkCount E_INVALIDARG, MR_VIDEO_RENDER_SERVICE answers only
///    the sink's own interfaces (E_INVALIDARG for the rest),
///    MR_VIDEO_MIXER_SERVICE E_INVALIDARG.
///  - Types: none listed; a type is accepted only with
///    MF_MT_ALL_SAMPLES_INDEPENDENT (== EVR plugins "type steps"), a frame
///    size and a subtype the mixer converts; GetCurrentMediaType before one
///    MF_E_TRANSFORM_TYPE_NOT_SET (the mixer's).
///  - Display control defaults: native 0x0, ideal min 1x1 max the display,
///    source 0..1, destination 0,0,0,0 (the window's client rectangle once
///    a window is set and no destination was), mode
///    PreservePicture|PreservePixel, border 0, prefs 0, fullscreen 0;
///    validation as recorded (see the methods); GetCurrentImage /
///    RepaintVideo MF_E_INVALIDREQUEST until a frame exists.
///  - An untyped stream posts nothing at a Start and nothing after a
///    sample; Pause / Stop post MEStreamSinkPaused / Stopped.
///
/// Vitreo's default mixer converts system-memory samples on the host
/// (M5's pixel conversion) where Windows' takes D3D9 surface samples only
/// (== EVR plugins "ProcessSample (1D memory buffer) -> 80004002"): this
/// acceptance is a known deviation.
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

/// MFCreateVideoRenderer(REFIID riidRenderer, void** ppVideoRenderer).
[[nodiscard]] u32 mf_create_video_renderer(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out);
/// MFCreateVideoRendererActivate(HWND hwndVideo, IMFActivate** ppActivate).
[[nodiscard]] u32 mf_create_video_renderer_activate(MfPlatManager& mgr, Marshaler& m, u64 hwnd, GuestAddr out);

/// evr.dll MFCreateVideoMixer(IUnknown* pOwner, REFIID riidDevice, REFIID
/// riid, void** ppv): the default mixer (evr_mixer_transform.hpp).
[[nodiscard]] u32 mf_create_video_mixer(MfPlatManager& mgr, Marshaler& m, GuestAddr owner, GuestAddr riid_device,
                                        GuestAddr riid, GuestAddr out);

/// evr.dll MFCreateVideoPresenter(IUnknown* pOwner, REFIID riidDevice,
/// REFIID riid, void** ppVideoPresenter): the default presenter (its
/// mixer-driving half is evr_present_engine.hpp).
[[nodiscard]] u32 mf_create_video_presenter(MfPlatManager& mgr, Marshaler& m, GuestAddr owner, GuestAddr riid_device,
                                            GuestAddr riid, GuestAddr out);
/// evr.dll MFCreateVideoMixerAndPresenter(IUnknown* pMixerOwner, IUnknown*
/// pPresenterOwner, REFIID riidMixer, void** ppvVideoMixer, REFIID
/// riidPresenter, void** ppvVideoPresenter).
[[nodiscard]] u32 mf_create_video_mixer_and_presenter(MfPlatManager& mgr, Marshaler& m, GuestAddr mixer_owner,
                                                      GuestAddr presenter_owner, GuestAddr riid_mixer,
                                                      GuestAddr out_mixer, GuestAddr riid_presenter,
                                                      GuestAddr out_presenter);

} // namespace vitreo::winapi::evr
