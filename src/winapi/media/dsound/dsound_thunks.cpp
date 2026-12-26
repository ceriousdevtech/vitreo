/// @file dsound_thunks.cpp
/// @brief dsound.dll export registration: DirectSoundCreate* and the COM method thunks.

#include "winapi/core/export_table.hpp"
#include "winapi/media/dsound/dsound_internal.hpp"

#include <string_view>

namespace vitreo::winapi::inline dsound {
namespace {

constexpr u32 DS_UNCERTIFIED = 1;

// ---------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------

/// The ordinal of a named dsound.dll export (dsound::kDsoundExports), 0 when
/// the name is not one of them.
constexpr u16 dsound_export_ordinal(std::string_view name) {
    for (const auto& e : dsound::kDsoundExports) {
        if (name == e.name) return e.ordinal;
    }
    return 0;
}

void dsound_out(Marshaler& m, u32 hr) { m.set_return(hr); }

auto dsound_fbits(Marshaler& m, usize index) { return float_bits(m.arg_f32(index)); }

void dsound_DirectSoundCreate(Marshaler& m, DirectSoundManager& manager) {
    manager.note_guest_bitness(m.cpu_is_64bit());
    dsound_out(m, manager.direct_sound_create(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), false));
}

void dsound_DirectSoundCreate8(Marshaler& m, DirectSoundManager& manager) {
    manager.note_guest_bitness(m.cpu_is_64bit());
    dsound_out(m, manager.direct_sound_create(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), true));
}

// DirectSoundEnumerateA/W and DirectSoundCaptureEnumerateA/W.
template <bool wide>
void dsound_DirectSoundEnumerate(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.enumerate(m.arg_ptr(0), m.arg_ptr(1), wide,
                                   false, m.cpu_is_64bit()));
}

template <bool wide>
void dsound_DirectSoundCaptureEnumerate(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.enumerate(m.arg_ptr(0), m.arg_ptr(1), wide,
                                   true, m.cpu_is_64bit()));
}

// DirectSoundCaptureCreate and DirectSoundCaptureCreate8.
template <bool version8>
void dsound_DirectSoundCaptureCreate(Marshaler& m, DirectSoundManager& manager) {
    manager.note_guest_bitness(m.cpu_is_64bit());
    m.set_return(manager.capture_create(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2),
                                        version8));
}

void dsound_GetDeviceID(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.get_device_id(m.arg_ptr(0), m.arg_ptr(1)));
}

// HRESULT DirectSoundFullDuplexCreate(LPCGUID, LPCGUID, LPCDSCBUFFERDESC,
//   LPCDSBUFFERDESC, HWND, DWORD, LPDIRECTSOUNDFULLDUPLEX*,
//   LPDIRECTSOUNDCAPTUREBUFFER8*, LPDIRECTSOUNDBUFFER8*, LPUNKNOWN)
void dsound_DirectSoundFullDuplexCreate(Marshaler& m, DirectSoundManager& manager) {
    manager.note_guest_bitness(m.cpu_is_64bit());
    m.set_return(manager.full_duplex_create(
        m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3), m.arg(4),
        m.arg32(5), m.arg_ptr(6), m.arg_ptr(7), m.arg_ptr(8), m.arg_ptr(9)));
}

void dsound_DllGetClassObject(Marshaler& m, DirectSoundManager& manager) {
    manager.note_guest_bitness(m.cpu_is_64bit());
    m.set_return(manager.dll_get_class_object(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)));
}

// S_FALSE: class objects may still be in use (the module stays loaded).
void dsound_DllCanUnloadNow(Marshaler& m) {
    m.set_return(1u);
}

// -- IDirectSound8 --

void dsound_Vitreo_DSound_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.query_interface(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)));
}

void dsound_Vitreo_DSound_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DSound_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.release(m.arg_ptr(0)));
}

void dsound_Vitreo_DSound_CreateSoundBuffer(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.create_sound_buffer(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2),
                                             m.arg_ptr(3)));
}

void dsound_Vitreo_DSound_GetCaps(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.get_caps(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSound_DuplicateSoundBuffer(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.duplicate_sound_buffer(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)));
}

void dsound_Vitreo_DSound_SetCooperativeLevel(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.set_cooperative_level(m.arg_ptr(0), m.arg(1), m.arg32(2)));
}

// Compact only matters for hardware buffer memory, which Vitreo has none of.
void dsound_Vitreo_DSound_Compact(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.is_initialized(m.arg_ptr(0)) ? dsound::DS_OK
                                                      : dsound::DSERR_UNINITIALIZED);
}

void dsound_Vitreo_DSound_GetSpeakerConfig(Marshaler& m, DirectSoundManager& manager) {
    if (!manager.is_initialized(m.arg_ptr(0))) {
        m.set_return(dsound::DSERR_UNINITIALIZED);
        return;
    }
    // DSSPEAKER_STEREO (4) with DSSPEAKER_GEOMETRY_WIDE (20) in the high
    // word: DSSPEAKER_COMBINED(DSSPEAKER_STEREO, DSSPEAKER_GEOMETRY_WIDE).
    constexpr u32 DSSPEAKER_STEREO_WIDE = 4u | (20u << 16);
    const GuestAddr out_ptr = m.arg_ptr(1);
    if (out_ptr == 0) { m.set_return(dsound::E_INVALIDARG); return; }
    (void)m.write_u32(out_ptr, DSSPEAKER_STEREO_WIDE);
    m.set_return(dsound::DS_OK);
}

void dsound_Vitreo_DSound_SetSpeakerConfig(Marshaler& m, DirectSoundManager& manager) {
    // Accepted and recorded by the driver on Windows; Vitreo always
    // renders through the host's own speaker configuration.
    m.set_return(manager.is_initialized(m.arg_ptr(0)) ? dsound::DS_OK
                                                      : dsound::DSERR_UNINITIALIZED);
}

void dsound_Vitreo_DSound_Initialize(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.initialize(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSound_VerifyCertification(Marshaler& m, DirectSoundManager& manager) {
    if (!manager.is_initialized(m.arg_ptr(0))) {
        m.set_return(dsound::DSERR_UNINITIALIZED);
        return;
    }
    // Learn: DS_CERTIFIED or DS_UNCERTIFIED; the software mixer is not a
    // certified driver.
    const GuestAddr out_ptr = m.arg_ptr(1);
    if (out_ptr == 0) { m.set_return(dsound::E_INVALIDARG); return; }
    (void)m.write_u32(out_ptr, DS_UNCERTIFIED);
    m.set_return(dsound::DS_OK);
}

// -- IDirectSoundBuffer8 --

void dsound_Vitreo_DSBuffer_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_query_interface(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)));
}

void dsound_Vitreo_DSBuffer_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DSBuffer_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_release(m.arg_ptr(0)));
}

void dsound_Vitreo_DSBuffer_GetCaps(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_caps(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSBuffer_GetCurrentPosition(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_current_position(m.arg_ptr(0), m.arg_ptr(1),
                                                     m.arg_ptr(2)));
}

void dsound_Vitreo_DSBuffer_GetFormat(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_format(m.arg_ptr(0), m.arg_ptr(1), m.arg32(2),
                                           m.arg_ptr(3)));
}

void dsound_Vitreo_DSBuffer_GetVolume(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_volume(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSBuffer_GetPan(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_pan(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSBuffer_GetFrequency(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_frequency(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSBuffer_GetStatus(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_status(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSBuffer_Initialize(Marshaler& m) {
    m.set_return(dsound::DSERR_ALREADYINITIALIZED);
}

void dsound_Vitreo_DSBuffer_Lock(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_lock(m.arg_ptr(0), m.arg32(1), m.arg32(2), m.arg_ptr(3),
                                     m.arg_ptr(4), m.arg_ptr(5), m.arg_ptr(6),
                                     m.arg32(7)));
}

void dsound_Vitreo_DSBuffer_Play(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_play(m.arg_ptr(0), m.arg32(1), m.arg32(2), m.arg32(3)));
}

void dsound_Vitreo_DSBuffer_SetCurrentPosition(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_set_current_position(m.arg_ptr(0), m.arg32(1)));
}

void dsound_Vitreo_DSBuffer_SetFormat(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_set_format(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSBuffer_SetVolume(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_set_volume(m.arg_ptr(0), static_cast<i32>(m.arg32(1))));
}

void dsound_Vitreo_DSBuffer_SetPan(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_set_pan(m.arg_ptr(0), static_cast<i32>(m.arg32(1))));
}

void dsound_Vitreo_DSBuffer_SetFrequency(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_set_frequency(m.arg_ptr(0), m.arg32(1)));
}

void dsound_Vitreo_DSBuffer_Stop(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_stop(m.arg_ptr(0)));
}

void dsound_Vitreo_DSBuffer_Unlock(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_unlock(m.arg_ptr(0), m.arg_ptr(1), m.arg32(2),
                                       m.arg_ptr(3), m.arg32(4)));
}

void dsound_Vitreo_DSBuffer_Restore(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_restore(m.arg_ptr(0)));
}

void dsound_Vitreo_DSBuffer_SetFX(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_set_fx(m.arg_ptr(0), m.arg32(1), m.arg_ptr(2),
                                       m.arg_ptr(3)));
}

void dsound_Vitreo_DSBuffer_AcquireResources(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_acquire_resources(m.arg_ptr(0), m.arg32(1), m.arg32(2),
                                                  m.arg_ptr(3)));
}

void dsound_Vitreo_DSBuffer_GetObjectInPath(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.buffer_get_object_in_path(m.arg_ptr(0), m.arg_ptr(1), m.arg32(2),
                                                   m.arg_ptr(3), m.arg_ptr(4)));
}

// -- IDirectSound3DListener (D3DVALUE arguments are floats: XMM on x64) --

void dsound_Vitreo_DS3DListener_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_query_interface(m.arg_ptr(0), m.arg_ptr(1),
                                                  m.arg_ptr(2)));
}

void dsound_Vitreo_DS3DListener_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DS3DListener_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_release(m.arg_ptr(0)));
}

void dsound_Vitreo_DS3DListener_GetAllParameters(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_get_all_parameters(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DS3DListener_GetDistanceFactor(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_get_distance_factor(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DS3DListener_GetDopplerFactor(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_get_doppler_factor(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DS3DListener_GetOrientation(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_get_orientation(m.arg_ptr(0), m.arg_ptr(1),
                                                  m.arg_ptr(2)));
}

void dsound_Vitreo_DS3DListener_GetPosition(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_get_position(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DS3DListener_GetRolloffFactor(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_get_rolloff_factor(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DS3DListener_GetVelocity(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_get_velocity(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DS3DListener_SetAllParameters(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_set_all_parameters(m.arg_ptr(0), m.arg_ptr(1),
                                                     m.arg32(2)));
}

void dsound_Vitreo_DS3DListener_SetDistanceFactor(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_set_distance_factor(m.arg_ptr(0), dsound_fbits(m, 1),
                                                      m.arg32(2)));
}

void dsound_Vitreo_DS3DListener_SetDopplerFactor(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_set_doppler_factor(m.arg_ptr(0), dsound_fbits(m, 1),
                                                     m.arg32(2)));
}

void dsound_Vitreo_DS3DListener_SetOrientation(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_set_orientation(
        m.arg_ptr(0), dsound_fbits(m, 1), dsound_fbits(m, 2), dsound_fbits(m, 3), dsound_fbits(m, 4), dsound_fbits(m, 5),
        dsound_fbits(m, 6), m.arg32(7)));
}

void dsound_Vitreo_DS3DListener_SetPosition(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_set_position(m.arg_ptr(0), dsound_fbits(m, 1), dsound_fbits(m, 2),
                                               dsound_fbits(m, 3), m.arg32(4)));
}

void dsound_Vitreo_DS3DListener_SetRolloffFactor(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_set_rolloff_factor(m.arg_ptr(0), dsound_fbits(m, 1),
                                                     m.arg32(2)));
}

void dsound_Vitreo_DS3DListener_SetVelocity(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_set_velocity(m.arg_ptr(0), dsound_fbits(m, 1), dsound_fbits(m, 2),
                                               dsound_fbits(m, 3), m.arg32(4)));
}

void dsound_Vitreo_DS3DListener_CommitDeferredSettings(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.listener_commit_deferred(m.arg_ptr(0)));
}

// -- IDirectSoundCapture8 (and its IUnknown facet) --

void dsound_Vitreo_DSCapture_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.capture_query_interface(m.arg_ptr(0), m.arg_ptr(1),
                                                 m.arg_ptr(2)));
}

void dsound_Vitreo_DSCapture_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.capture_add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DSCapture_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.capture_release(m.arg_ptr(0)));
}

void dsound_Vitreo_DSCapture_CreateCaptureBuffer(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.capture_create_buffer(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2),
                                               m.arg_ptr(3)));
}

void dsound_Vitreo_DSCapture_GetCaps(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.capture_get_caps(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSCapture_Initialize(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.capture_initialize(m.arg_ptr(0), m.arg_ptr(1)));
}

// -- IDirectSoundCaptureBuffer8 (and its IUnknown facet) --

void dsound_Vitreo_DSCBuffer_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_query_interface(m.arg_ptr(0), m.arg_ptr(1),
                                                 m.arg_ptr(2)));
}

void dsound_Vitreo_DSCBuffer_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DSCBuffer_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_release(m.arg_ptr(0)));
}

void dsound_Vitreo_DSCBuffer_GetCaps(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_get_caps(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSCBuffer_GetCurrentPosition(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_get_current_position(m.arg_ptr(0), m.arg_ptr(1),
                                                      m.arg_ptr(2)));
}

void dsound_Vitreo_DSCBuffer_GetFormat(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_get_format(m.arg_ptr(0), m.arg_ptr(1), m.arg32(2),
                                            m.arg_ptr(3)));
}

void dsound_Vitreo_DSCBuffer_GetStatus(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_get_status(m.arg_ptr(0), m.arg_ptr(1)));
}

void dsound_Vitreo_DSCBuffer_Initialize(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_initialize(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)));
}

void dsound_Vitreo_DSCBuffer_Lock(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_lock(m.arg_ptr(0), m.arg32(1), m.arg32(2), m.arg_ptr(3),
                                      m.arg_ptr(4), m.arg_ptr(5), m.arg_ptr(6),
                                      m.arg32(7)));
}

void dsound_Vitreo_DSCBuffer_Start(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_start(m.arg_ptr(0), m.arg32(1)));
}

void dsound_Vitreo_DSCBuffer_Stop(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_stop(m.arg_ptr(0)));
}

void dsound_Vitreo_DSCBuffer_Unlock(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_unlock(m.arg_ptr(0), m.arg_ptr(1), m.arg32(2),
                                        m.arg_ptr(3), m.arg32(4)));
}

void dsound_Vitreo_DSCBuffer_GetObjectInPath(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_get_object_in_path(m.arg_ptr(0), m.arg_ptr(1),
                                                    m.arg32(2), m.arg_ptr(3),
                                                    m.arg_ptr(4)));
}

void dsound_Vitreo_DSCBuffer_GetFXStatus(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.cbuffer_get_fx_status(m.arg_ptr(0), m.arg32(1), m.arg_ptr(2)));
}

// -- IDirectSoundNotify --

void dsound_Vitreo_DSNotify_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.notify_query_interface(m.arg_ptr(0), m.arg_ptr(1),
                                                m.arg_ptr(2)));
}

void dsound_Vitreo_DSNotify_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.notify_add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DSNotify_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.notify_release(m.arg_ptr(0)));
}

void dsound_Vitreo_DSNotify_SetNotificationPositions(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.notify_set_positions(m.arg_ptr(0), m.arg32(1), m.arg_ptr(2)));
}

// -- IDirectSoundFullDuplex --

void dsound_Vitreo_DSFullDuplex_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.full_duplex_query_interface(m.arg_ptr(0), m.arg_ptr(1),
                                                     m.arg_ptr(2)));
}

void dsound_Vitreo_DSFullDuplex_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.full_duplex_add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DSFullDuplex_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.full_duplex_release(m.arg_ptr(0)));
}

void dsound_Vitreo_DSFullDuplex_Initialize(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.full_duplex_initialize(
        m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3), m.arg_ptr(4), m.arg(5),
        m.arg32(6), m.arg_ptr(7), m.arg_ptr(8)));
}

// -- IClassFactory --

void dsound_Vitreo_DSClassFactory_QueryInterface(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.factory_query_interface(m.arg_ptr(0), m.arg_ptr(1),
                                                 m.arg_ptr(2)));
}

void dsound_Vitreo_DSClassFactory_AddRef(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.factory_add_ref(m.arg_ptr(0)));
}

void dsound_Vitreo_DSClassFactory_Release(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.factory_release(m.arg_ptr(0)));
}

void dsound_Vitreo_DSClassFactory_CreateInstance(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.factory_create_instance(m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2),
                                                 m.arg_ptr(3)));
}

void dsound_Vitreo_DSClassFactory_LockServer(Marshaler& m, DirectSoundManager& manager) {
    m.set_return(manager.factory_lock_server(m.arg_ptr(0), m.arg32(1)));
}

// The DLL's named exports, in registration order.
constexpr ExportRow<DirectSoundManager> kDsoundExportRows[] = {
    row<DirectSoundManager, dsound_DirectSoundCreate>(
        "DirectSoundCreate", dsound_export_ordinal("DirectSoundCreate"), 12),
    row<DirectSoundManager, dsound_DirectSoundCreate8>(
        "DirectSoundCreate8", dsound_export_ordinal("DirectSoundCreate8"), 12),
    row<DirectSoundManager, dsound_DirectSoundEnumerate<false>>(
        "DirectSoundEnumerateA", dsound_export_ordinal("DirectSoundEnumerateA"), 8),
    row<DirectSoundManager, dsound_DirectSoundCaptureEnumerate<false>>(
        "DirectSoundCaptureEnumerateA", dsound_export_ordinal("DirectSoundCaptureEnumerateA"), 8),
    row<DirectSoundManager, dsound_DirectSoundEnumerate<true>>(
        "DirectSoundEnumerateW", dsound_export_ordinal("DirectSoundEnumerateW"), 8),
    row<DirectSoundManager, dsound_DirectSoundCaptureEnumerate<true>>(
        "DirectSoundCaptureEnumerateW", dsound_export_ordinal("DirectSoundCaptureEnumerateW"), 8),
    row<DirectSoundManager, dsound_DirectSoundCaptureCreate<false>>(
        "DirectSoundCaptureCreate", dsound_export_ordinal("DirectSoundCaptureCreate"), 12),
    row<DirectSoundManager, dsound_DirectSoundCaptureCreate<true>>(
        "DirectSoundCaptureCreate8", dsound_export_ordinal("DirectSoundCaptureCreate8"), 12),
    row<DirectSoundManager, dsound_GetDeviceID>(
        "GetDeviceID", dsound_export_ordinal("GetDeviceID"), 8),
    row<DirectSoundManager, dsound_DirectSoundFullDuplexCreate>(
        "DirectSoundFullDuplexCreate", dsound_export_ordinal("DirectSoundFullDuplexCreate"), 40),
    row<DirectSoundManager, dsound_DllGetClassObject>(
        "DllGetClassObject", dsound_export_ordinal("DllGetClassObject"), 12),
    row<DirectSoundManager, dsound_DllCanUnloadNow>(
        "DllCanUnloadNow", dsound_export_ordinal("DllCanUnloadNow"), 0),
};

// The COM method thunks the vtables point at (no ordinal), in registration order.
constexpr ExportRow<DirectSoundManager> kDsoundMethodRows[] = {
    // -- IDirectSound8 --
    row<DirectSoundManager, dsound_Vitreo_DSound_QueryInterface>(
        "Vitreo_DSound_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSound_AddRef>("Vitreo_DSound_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSound_Release>("Vitreo_DSound_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSound_CreateSoundBuffer>(
        "Vitreo_DSound_CreateSoundBuffer", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSound_GetCaps>("Vitreo_DSound_GetCaps", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSound_DuplicateSoundBuffer>(
        "Vitreo_DSound_DuplicateSoundBuffer", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSound_SetCooperativeLevel>(
        "Vitreo_DSound_SetCooperativeLevel", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSound_Compact>("Vitreo_DSound_Compact", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSound_GetSpeakerConfig>(
        "Vitreo_DSound_GetSpeakerConfig", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSound_SetSpeakerConfig>(
        "Vitreo_DSound_SetSpeakerConfig", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSound_Initialize>("Vitreo_DSound_Initialize", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSound_VerifyCertification>(
        "Vitreo_DSound_VerifyCertification", 0, 8),

    // -- IDirectSoundBuffer8 --
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_QueryInterface>(
        "Vitreo_DSBuffer_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_AddRef>("Vitreo_DSBuffer_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_Release>("Vitreo_DSBuffer_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetCaps>("Vitreo_DSBuffer_GetCaps", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetCurrentPosition>(
        "Vitreo_DSBuffer_GetCurrentPosition", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetFormat>("Vitreo_DSBuffer_GetFormat", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetVolume>("Vitreo_DSBuffer_GetVolume", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetPan>("Vitreo_DSBuffer_GetPan", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetFrequency>(
        "Vitreo_DSBuffer_GetFrequency", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetStatus>("Vitreo_DSBuffer_GetStatus", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_Initialize>("Vitreo_DSBuffer_Initialize", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_Lock>("Vitreo_DSBuffer_Lock", 0, 32),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_Play>("Vitreo_DSBuffer_Play", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_SetCurrentPosition>(
        "Vitreo_DSBuffer_SetCurrentPosition", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_SetFormat>("Vitreo_DSBuffer_SetFormat", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_SetVolume>("Vitreo_DSBuffer_SetVolume", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_SetPan>("Vitreo_DSBuffer_SetPan", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_SetFrequency>(
        "Vitreo_DSBuffer_SetFrequency", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_Stop>("Vitreo_DSBuffer_Stop", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_Unlock>("Vitreo_DSBuffer_Unlock", 0, 20),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_Restore>("Vitreo_DSBuffer_Restore", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_SetFX>("Vitreo_DSBuffer_SetFX", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_AcquireResources>(
        "Vitreo_DSBuffer_AcquireResources", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSBuffer_GetObjectInPath>(
        "Vitreo_DSBuffer_GetObjectInPath", 0, 20),

    // -- IDirectSound3DListener (D3DVALUE arguments are floats: XMM on x64) --
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_QueryInterface>(
        "Vitreo_DS3DListener_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_AddRef>("Vitreo_DS3DListener_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_Release>(
        "Vitreo_DS3DListener_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_GetAllParameters>(
        "Vitreo_DS3DListener_GetAllParameters", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_GetDistanceFactor>(
        "Vitreo_DS3DListener_GetDistanceFactor", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_GetDopplerFactor>(
        "Vitreo_DS3DListener_GetDopplerFactor", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_GetOrientation>(
        "Vitreo_DS3DListener_GetOrientation", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_GetPosition>(
        "Vitreo_DS3DListener_GetPosition", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_GetRolloffFactor>(
        "Vitreo_DS3DListener_GetRolloffFactor", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_GetVelocity>(
        "Vitreo_DS3DListener_GetVelocity", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_SetAllParameters>(
        "Vitreo_DS3DListener_SetAllParameters", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_SetDistanceFactor>(
        "Vitreo_DS3DListener_SetDistanceFactor", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_SetDopplerFactor>(
        "Vitreo_DS3DListener_SetDopplerFactor", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_SetOrientation>(
        "Vitreo_DS3DListener_SetOrientation", 0, 32),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_SetPosition>(
        "Vitreo_DS3DListener_SetPosition", 0, 20),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_SetRolloffFactor>(
        "Vitreo_DS3DListener_SetRolloffFactor", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_SetVelocity>(
        "Vitreo_DS3DListener_SetVelocity", 0, 20),
    row<DirectSoundManager, dsound_Vitreo_DS3DListener_CommitDeferredSettings>(
        "Vitreo_DS3DListener_CommitDeferredSettings", 0, 4),

    // -- IDirectSoundCapture8 (and its IUnknown facet) --
    row<DirectSoundManager, dsound_Vitreo_DSCapture_QueryInterface>(
        "Vitreo_DSCapture_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSCapture_AddRef>("Vitreo_DSCapture_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSCapture_Release>("Vitreo_DSCapture_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSCapture_CreateCaptureBuffer>(
        "Vitreo_DSCapture_CreateCaptureBuffer", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSCapture_GetCaps>("Vitreo_DSCapture_GetCaps", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSCapture_Initialize>(
        "Vitreo_DSCapture_Initialize", 0, 8),

    // -- IDirectSoundCaptureBuffer8 (and its IUnknown facet) --
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_QueryInterface>(
        "Vitreo_DSCBuffer_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_AddRef>("Vitreo_DSCBuffer_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_Release>("Vitreo_DSCBuffer_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_GetCaps>("Vitreo_DSCBuffer_GetCaps", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_GetCurrentPosition>(
        "Vitreo_DSCBuffer_GetCurrentPosition", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_GetFormat>("Vitreo_DSCBuffer_GetFormat", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_GetStatus>("Vitreo_DSCBuffer_GetStatus", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_Initialize>(
        "Vitreo_DSCBuffer_Initialize", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_Lock>("Vitreo_DSCBuffer_Lock", 0, 32),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_Start>("Vitreo_DSCBuffer_Start", 0, 8),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_Stop>("Vitreo_DSCBuffer_Stop", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_Unlock>("Vitreo_DSCBuffer_Unlock", 0, 20),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_GetObjectInPath>(
        "Vitreo_DSCBuffer_GetObjectInPath", 0, 20),
    row<DirectSoundManager, dsound_Vitreo_DSCBuffer_GetFXStatus>(
        "Vitreo_DSCBuffer_GetFXStatus", 0, 12),

    // -- IDirectSoundNotify --
    row<DirectSoundManager, dsound_Vitreo_DSNotify_QueryInterface>(
        "Vitreo_DSNotify_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSNotify_AddRef>("Vitreo_DSNotify_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSNotify_Release>("Vitreo_DSNotify_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSNotify_SetNotificationPositions>(
        "Vitreo_DSNotify_SetNotificationPositions", 0, 12),

    // -- IDirectSoundFullDuplex --
    row<DirectSoundManager, dsound_Vitreo_DSFullDuplex_QueryInterface>(
        "Vitreo_DSFullDuplex_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSFullDuplex_AddRef>("Vitreo_DSFullDuplex_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSFullDuplex_Release>(
        "Vitreo_DSFullDuplex_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSFullDuplex_Initialize>(
        "Vitreo_DSFullDuplex_Initialize", 0, 36),

    // -- IClassFactory --
    row<DirectSoundManager, dsound_Vitreo_DSClassFactory_QueryInterface>(
        "Vitreo_DSClassFactory_QueryInterface", 0, 12),
    row<DirectSoundManager, dsound_Vitreo_DSClassFactory_AddRef>(
        "Vitreo_DSClassFactory_AddRef", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSClassFactory_Release>(
        "Vitreo_DSClassFactory_Release", 0, 4),
    row<DirectSoundManager, dsound_Vitreo_DSClassFactory_CreateInstance>(
        "Vitreo_DSClassFactory_CreateInstance", 0, 16),
    row<DirectSoundManager, dsound_Vitreo_DSClassFactory_LockServer>(
        "Vitreo_DSClassFactory_LockServer", 0, 8),
};

} // namespace

DllExports create_dsound_thunks(DirectSoundManager& manager) {
    DllExports exports;
    append_rows(exports, kDsoundExportRows, manager);
    append_rows(exports, kDsoundMethodRows, manager);
    return exports;
}

} // namespace vitreo::winapi::dsound
