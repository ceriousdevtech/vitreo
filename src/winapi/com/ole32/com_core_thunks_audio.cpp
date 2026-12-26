// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_core_thunks_audio.cpp
/// @brief ole32 thunks for the MMDevice enumerator/endpoint and the WASAPI audio
/// client, render/capture and property-store objects.

#include "com_core.hpp"
#include "winapi/core/marshaler.hpp"
#include "com_core_thunks_internal.hpp"
#include "winapi/core/export_table.hpp"

namespace vitreo::winapi::inline ole32 {

namespace {

void ole32_Vitreo_MMDeviceEnumerator_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_query_interface(m)); }
void ole32_Vitreo_MMDeviceEnumerator_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_add_ref(m)); }
void ole32_Vitreo_MMDeviceEnumerator_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_release(m)); }
void ole32_Vitreo_MMDeviceEnumerator_EnumAudioEndpoints(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_enum_audio_endpoints(m)); }
void ole32_Vitreo_MMDeviceEnumerator_GetDefaultAudioEndpoint(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_get_default_audio_endpoint(m)); }
void ole32_Vitreo_MMDeviceEnumerator_GetDevice(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_get_device(m)); }
void ole32_Vitreo_MMDeviceEnumerator_RegisterEndpointNotificationCallback(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_register_notification(m)); }
void ole32_Vitreo_MMDeviceEnumerator_UnregisterEndpointNotificationCallback(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_enumerator_unregister_notification(m)); }
void ole32_Vitreo_MMDeviceCollection_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_collection_query_interface(m)); }
void ole32_Vitreo_MMDeviceCollection_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_collection_add_ref(m)); }
void ole32_Vitreo_MMDeviceCollection_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_collection_release(m)); }
void ole32_Vitreo_MMDeviceCollection_GetCount(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_collection_get_count(m)); }
void ole32_Vitreo_MMDeviceCollection_Item(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_collection_item(m)); }
void ole32_Vitreo_MMDevice_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_query_interface(m)); }
void ole32_Vitreo_MMDevice_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_add_ref(m)); }
void ole32_Vitreo_MMDevice_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_release(m)); }
void ole32_Vitreo_MMDevice_Activate(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_activate(m)); }
void ole32_Vitreo_MMDevice_OpenPropertyStore(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_open_property_store(m)); }
void ole32_Vitreo_MMDevice_GetId(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_get_id(m)); }
void ole32_Vitreo_MMDevice_GetState(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmdevice_get_state(m)); }
void ole32_Vitreo_MMEndpoint_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmendpoint_query_interface(m)); }
void ole32_Vitreo_MMEndpoint_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmendpoint_add_ref(m)); }
void ole32_Vitreo_MMEndpoint_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmendpoint_release(m)); }
void ole32_Vitreo_MMEndpoint_GetDataFlow(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.mmendpoint_get_data_flow(m)); }
void ole32_Vitreo_AudioActivation_Worker(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_activation_worker(m)); }
void ole32_Vitreo_AudioActivation_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_activation_query_interface(m)); }
void ole32_Vitreo_AudioActivation_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_activation_add_ref(m)); }
void ole32_Vitreo_AudioActivation_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_activation_release(m)); }
void ole32_Vitreo_AudioActivation_GetResult(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_activation_get_result(m)); }
void ole32_Vitreo_AudioClient_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_query_interface(m)); }
void ole32_Vitreo_AudioClient_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_add_ref(m)); }
void ole32_Vitreo_AudioClient_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_release(m)); }
void ole32_Vitreo_AudioClient_Initialize(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_initialize(m)); }
void ole32_Vitreo_AudioClient2_IsOffloadCapable(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_is_offload_capable(m)); }
void ole32_Vitreo_AudioClient2_SetClientProperties(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_set_properties(m)); }
void ole32_Vitreo_AudioClient2_GetBufferSizeLimits(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_get_buffer_size_limits(m)); }
void ole32_Vitreo_AudioClient3_GetSharedModeEnginePeriod(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_shared_period(m)); }
void ole32_Vitreo_AudioClient3_GetCurrentSharedModeEnginePeriod(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_current_shared_period(m)); }
void ole32_Vitreo_AudioClient3_InitializeSharedAudioStream(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_initialize_shared(m)); }
void ole32_Vitreo_AudioClient_GetBufferSize(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_get_buffer_size(m)); }
void ole32_Vitreo_AudioClient_GetStreamLatency(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_get_stream_latency(m)); }
void ole32_Vitreo_AudioClient_GetCurrentPadding(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_get_current_padding(m)); }
void ole32_Vitreo_AudioClient_IsFormatSupported(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_is_format_supported(m)); }
void ole32_Vitreo_AudioClient_GetMixFormat(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_get_mix_format(m)); }
void ole32_Vitreo_AudioClient_GetDevicePeriod(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_get_device_period(m)); }
void ole32_Vitreo_AudioClient_Start(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_start(m)); }
void ole32_Vitreo_AudioClient_Stop(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_stop(m)); }
void ole32_Vitreo_AudioClient_Reset(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_reset(m)); }
void ole32_Vitreo_AudioClient_SetEventHandle(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_set_event_handle(m)); }
void ole32_Vitreo_AudioClient_GetService(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_client_get_service(m)); }
void ole32_Vitreo_AudioRenderClient_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_render_client_query_interface(m)); }
void ole32_Vitreo_AudioRenderClient_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_render_client_add_ref(m)); }
void ole32_Vitreo_AudioRenderClient_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_render_client_release(m)); }
void ole32_Vitreo_AudioRenderClient_GetBuffer(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_render_client_get_buffer(m)); }
void ole32_Vitreo_AudioRenderClient_ReleaseBuffer(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_render_client_release_buffer(m)); }
void ole32_Vitreo_AudioCaptureClient_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_capture_client_query_interface(m)); }
void ole32_Vitreo_AudioCaptureClient_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_capture_client_add_ref(m)); }
void ole32_Vitreo_AudioCaptureClient_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_capture_client_release(m)); }
void ole32_Vitreo_AudioCaptureClient_GetBuffer(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_capture_client_get_buffer(m)); }
void ole32_Vitreo_AudioCaptureClient_ReleaseBuffer(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_capture_client_release_buffer(m)); }
void ole32_Vitreo_AudioCaptureClient_GetNextPacketSize(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.audio_capture_client_get_next_packet_size(m)); }
void ole32_Vitreo_AudioPropertyStore_QueryInterface(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_query_interface(m)); }
void ole32_Vitreo_AudioPropertyStore_AddRef(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_add_ref(m)); }
void ole32_Vitreo_AudioPropertyStore_Release(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_release(m)); }
void ole32_Vitreo_AudioPropertyStore_GetCount(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_get_count(m)); }
void ole32_Vitreo_AudioPropertyStore_GetAt(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_get_at(m)); }
void ole32_Vitreo_AudioPropertyStore_GetValue(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_get_value(m)); }
void ole32_Vitreo_AudioPropertyStore_SetValue(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_set_value(m)); }
void ole32_Vitreo_AudioPropertyStore_Commit(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.property_store_commit(m)); }

constexpr ExportRow<ComCoreManager> kComAudioExports[] = {
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_QueryInterface>("Vitreo_MMDeviceEnumerator_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_AddRef>("Vitreo_MMDeviceEnumerator_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_Release>("Vitreo_MMDeviceEnumerator_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_EnumAudioEndpoints>("Vitreo_MMDeviceEnumerator_EnumAudioEndpoints", 0, 16),
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_GetDefaultAudioEndpoint>("Vitreo_MMDeviceEnumerator_GetDefaultAudioEndpoint", 0, 16),
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_GetDevice>("Vitreo_MMDeviceEnumerator_GetDevice", 0, 12),
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_RegisterEndpointNotificationCallback>("Vitreo_MMDeviceEnumerator_RegisterEndpointNotificationCallback", 0, 8),
    row<ComCoreManager, ole32_Vitreo_MMDeviceEnumerator_UnregisterEndpointNotificationCallback>("Vitreo_MMDeviceEnumerator_UnregisterEndpointNotificationCallback", 0, 8),
    row<ComCoreManager, ole32_Vitreo_MMDeviceCollection_QueryInterface>("Vitreo_MMDeviceCollection_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_MMDeviceCollection_AddRef>("Vitreo_MMDeviceCollection_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMDeviceCollection_Release>("Vitreo_MMDeviceCollection_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMDeviceCollection_GetCount>("Vitreo_MMDeviceCollection_GetCount", 0, 8),
    row<ComCoreManager, ole32_Vitreo_MMDeviceCollection_Item>("Vitreo_MMDeviceCollection_Item", 0, 12),
    row<ComCoreManager, ole32_Vitreo_MMDevice_QueryInterface>("Vitreo_MMDevice_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_MMDevice_AddRef>("Vitreo_MMDevice_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMDevice_Release>("Vitreo_MMDevice_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMDevice_Activate>("Vitreo_MMDevice_Activate", 0, 20),
    row<ComCoreManager, ole32_Vitreo_MMDevice_OpenPropertyStore>("Vitreo_MMDevice_OpenPropertyStore", 0, 12),
    row<ComCoreManager, ole32_Vitreo_MMDevice_GetId>("Vitreo_MMDevice_GetId", 0, 8),
    row<ComCoreManager, ole32_Vitreo_MMDevice_GetState>("Vitreo_MMDevice_GetState", 0, 8),
    row<ComCoreManager, ole32_Vitreo_MMEndpoint_QueryInterface>("Vitreo_MMEndpoint_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_MMEndpoint_AddRef>("Vitreo_MMEndpoint_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMEndpoint_Release>("Vitreo_MMEndpoint_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_MMEndpoint_GetDataFlow>("Vitreo_MMEndpoint_GetDataFlow", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioActivation_Worker>("Vitreo_AudioActivation_Worker", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioActivation_QueryInterface>("Vitreo_AudioActivation_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioActivation_AddRef>("Vitreo_AudioActivation_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioActivation_Release>("Vitreo_AudioActivation_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioActivation_GetResult>("Vitreo_AudioActivation_GetResult", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioClient_QueryInterface>("Vitreo_AudioClient_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioClient_AddRef>("Vitreo_AudioClient_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioClient_Release>("Vitreo_AudioClient_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioClient_Initialize>("Vitreo_AudioClient_Initialize", 0, 36),
    row<ComCoreManager, ole32_Vitreo_AudioClient2_IsOffloadCapable>("Vitreo_AudioClient2_IsOffloadCapable", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioClient2_SetClientProperties>("Vitreo_AudioClient2_SetClientProperties", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioClient2_GetBufferSizeLimits>("Vitreo_AudioClient2_GetBufferSizeLimits", 0, 20),
    row<ComCoreManager, ole32_Vitreo_AudioClient3_GetSharedModeEnginePeriod>("Vitreo_AudioClient3_GetSharedModeEnginePeriod", 0, 24),
    row<ComCoreManager, ole32_Vitreo_AudioClient3_GetCurrentSharedModeEnginePeriod>("Vitreo_AudioClient3_GetCurrentSharedModeEnginePeriod", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioClient3_InitializeSharedAudioStream>("Vitreo_AudioClient3_InitializeSharedAudioStream", 0, 20),
    row<ComCoreManager, ole32_Vitreo_AudioClient_GetBufferSize>("Vitreo_AudioClient_GetBufferSize", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioClient_GetStreamLatency>("Vitreo_AudioClient_GetStreamLatency", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioClient_GetCurrentPadding>("Vitreo_AudioClient_GetCurrentPadding", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioClient_IsFormatSupported>("Vitreo_AudioClient_IsFormatSupported", 0, 16),
    row<ComCoreManager, ole32_Vitreo_AudioClient_GetMixFormat>("Vitreo_AudioClient_GetMixFormat", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioClient_GetDevicePeriod>("Vitreo_AudioClient_GetDevicePeriod", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioClient_Start>("Vitreo_AudioClient_Start", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioClient_Stop>("Vitreo_AudioClient_Stop", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioClient_Reset>("Vitreo_AudioClient_Reset", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioClient_SetEventHandle>("Vitreo_AudioClient_SetEventHandle", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioClient_GetService>("Vitreo_AudioClient_GetService", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioRenderClient_QueryInterface>("Vitreo_AudioRenderClient_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioRenderClient_AddRef>("Vitreo_AudioRenderClient_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioRenderClient_Release>("Vitreo_AudioRenderClient_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioRenderClient_GetBuffer>("Vitreo_AudioRenderClient_GetBuffer", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioRenderClient_ReleaseBuffer>("Vitreo_AudioRenderClient_ReleaseBuffer", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioCaptureClient_QueryInterface>("Vitreo_AudioCaptureClient_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioCaptureClient_AddRef>("Vitreo_AudioCaptureClient_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioCaptureClient_Release>("Vitreo_AudioCaptureClient_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioCaptureClient_GetBuffer>("Vitreo_AudioCaptureClient_GetBuffer", 0, 24),
    row<ComCoreManager, ole32_Vitreo_AudioCaptureClient_ReleaseBuffer>("Vitreo_AudioCaptureClient_ReleaseBuffer", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioCaptureClient_GetNextPacketSize>("Vitreo_AudioCaptureClient_GetNextPacketSize", 0, 8),
};

constexpr ExportRow<ComCoreManager> kComAudioPropertyStoreExports[] = {
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_QueryInterface>("Vitreo_AudioPropertyStore_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_AddRef>("Vitreo_AudioPropertyStore_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_Release>("Vitreo_AudioPropertyStore_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_GetCount>("Vitreo_AudioPropertyStore_GetCount", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_GetAt>("Vitreo_AudioPropertyStore_GetAt", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_GetValue>("Vitreo_AudioPropertyStore_GetValue", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_SetValue>("Vitreo_AudioPropertyStore_SetValue", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AudioPropertyStore_Commit>("Vitreo_AudioPropertyStore_Commit", 0, 4),
};

}  // namespace

/// MMDevice enumerator, endpoint and audio-client vtable methods plus the
/// WASAPI service exports.
void append_com_audio_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kComAudioExports, mgr);
    append_wasapi_service_exports(exports, mgr);
    append_rows(exports, kComAudioPropertyStoreExports, mgr);
}

} // namespace vitreo::winapi::ole32
