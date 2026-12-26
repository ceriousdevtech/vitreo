// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file fwd.hpp
/// @brief Forward declarations of the WinAPI types that code outside their DLL names.
///
/// One block per DLL directory, each in the namespace its type is declared in
/// today. Include this instead of writing a forward declaration of a type
/// from another DLL by hand; when a DLL moves to its own namespace, its block
/// moves here once. A declaration must match the definition exactly
/// (class-key and namespace): the header named beside each one is the
/// definition.

// advapi32
namespace vitreo::winapi::inline advapi32 {
class RegistryThunks;  // winapi/advapi32/registry/registry.hpp
class ScmManager;  // winapi/advapi32/services/scm.hpp
class SecurityStubs;  // winapi/advapi32/security/security.hpp
}  // namespace vitreo::winapi::advapi32

// com/ole32
namespace vitreo::winapi::inline ole32 {
class ComCoreManager;  // winapi/com/ole32/com_core.hpp
class ComTaskMemoryManager;  // winapi/com/ole32/task_memory.hpp
struct StorageNode;  // winapi/com/ole32/storage.hpp
}  // namespace vitreo::winapi::ole32

// common
namespace vitreo::winapi {
class DeviceChangeHub;  // winapi/common/device_change_hub.hpp
class GamepadHidCatalog;  // winapi/common/gamepad_hid_catalog.hpp
class GuestElevationState;  // winapi/common/elevation.hpp
class HidCompletionSignal;  // winapi/common/gamepad_hid_catalog.hpp
}  // namespace vitreo::winapi

// core
namespace vitreo::winapi {
struct DllExports;  // winapi/core/thunk_registry.hpp
class Marshaler;  // winapi/core/marshaler.hpp
class ThunkRegistry;  // winapi/core/thunk_registry.hpp
}  // namespace vitreo::winapi

// graphics/common
namespace vitreo::winapi::inline graphics {
class FenceWakeWord;  // winapi/graphics/common/gpu_fence_wait.hpp
class SharedKeyedMutex;  // winapi/graphics/common/shared_keyed_mutex.hpp
}  // namespace vitreo::winapi::graphics

// graphics/d3d11
namespace vitreo::winapi::inline d3d11 {
class D3D11Manager;  // winapi/graphics/d3d11/d3d11.hpp
}  // namespace vitreo::winapi::d3d11

// graphics/dwrite
namespace vitreo::winapi::inline dwrite {
class DWriteManager;  // winapi/graphics/dwrite/dwrite.hpp
}  // namespace vitreo::winapi::dwrite

// graphics/dxgi
namespace vitreo::winapi::inline dxgi {
class DxgiManager;  // winapi/graphics/dxgi/dxgi.hpp
}  // namespace vitreo::winapi::dxgi

// graphics/gdi32
namespace vitreo::winapi::inline gdi32 {
struct ClipRect;  // winapi/graphics/gdi32/gdi32.hpp
class GdiManager;  // winapi/graphics/gdi32/gdi32.hpp
}  // namespace vitreo::winapi::gdi32

// graphics/opengl32
namespace vitreo::winapi::inline gl {
class GlContext;  // winapi/graphics/opengl32/gl_context.hpp
}  // namespace vitreo::winapi::gl

// kernel32
namespace vitreo::winapi::inline kernel32 {
class ConsoleManager;  // winapi/kernel32/console/console.hpp
class EnvironmentManager;  // winapi/kernel32/environment/environment.hpp
class FileOpsManager;  // winapi/kernel32/filesystem/file_ops.hpp
class FileSearchManager;  // winapi/kernel32/filesystem/file_search.hpp
class GlobalLocalManager;  // winapi/kernel32/memory/global_local.hpp
class HeapExtended;  // winapi/kernel32/memory/heap_ext.hpp
class Kernel32ExtManager;  // winapi/kernel32/kernel32_ext.hpp
class LocaleStringManager;  // winapi/kernel32/locale/locale_string.hpp
class ProcessManager;  // winapi/kernel32/process/process.hpp
class SysInfoManager;  // winapi/kernel32/system/sysinfo.hpp
}  // namespace vitreo::winapi::kernel32

// media/dinput
namespace vitreo::winapi::inline dinput {
class DirectInputManager;  // winapi/media/dinput/dinput.hpp
}  // namespace vitreo::winapi::dinput

// media/mf
namespace vitreo::winapi::inline mf {
struct MfSessionState;  // winapi/media/mf/mf_topology.hpp
}  // namespace vitreo::winapi::mf

// media/mfplat
namespace vitreo::winapi::inline mfplat {
class MfAsync;  // winapi/media/mfplat/mf_async.hpp
class MfAttributeObject;  // winapi/media/mfplat/mf_attribute_store.hpp
class MfBufferObject;  // winapi/media/mfplat/mf_buffers.hpp
class MfEventQueueObject;  // winapi/media/mfplat/mf_events.hpp
class MfPlatManager;  // winapi/media/mfplat/mf_attributes.hpp
class MfRegistry;  // winapi/media/mfplat/mf_registry_access.hpp
class MfRuntime;  // winapi/media/mfplat/mf_services.hpp
class MfSampleObject;  // winapi/media/mfplat/mf_samples.hpp
class MftDriver;  // winapi/media/mfplat/mft_driver.hpp
}  // namespace vitreo::winapi::mfplat

// media/mfreadwrite
namespace vitreo::winapi::inline mfreadwrite {
class MfReaderSource;  // winapi/media/mfreadwrite/mf_reader_source.hpp
}  // namespace vitreo::winapi::mfreadwrite

// media/mfsrc
namespace vitreo::winapi::inline mfsrc {
class MfMediaSourceObject;  // winapi/media/mfsrc/mf_media_source.hpp
class MfMediaStreamObject;  // winapi/media/mfsrc/mf_media_source.hpp
}  // namespace vitreo::winapi::mfsrc

// media/msvfw32
namespace vitreo::winapi::inline msvfw32 {
class Msvfw32Manager;  // winapi/media/msvfw32/msvfw32.hpp
}  // namespace vitreo::winapi::msvfw32

// msvcrt
namespace vitreo::winapi::inline msvcrt {
class CrtDataBlock;  // winapi/msvcrt/runtime/crt_data.hpp
struct CxxDispatchResult;  // winapi/msvcrt/runtime/cxx_eh.hpp
struct CxxGuestCalls;  // winapi/msvcrt/runtime/cxx_eh.hpp
}  // namespace vitreo::winapi::msvcrt

// networking/ws2_32
namespace vitreo::winapi::inline ws2_32 {
class Ws2Manager;  // winapi/networking/ws2_32/ws2_32.hpp
}  // namespace vitreo::winapi::ws2_32

// system/bcrypt
namespace vitreo::winapi::inline bcrypt {
class BcryptManager;  // winapi/system/bcrypt/bcrypt.hpp
}  // namespace vitreo::winapi::bcrypt

// system/crypt32
namespace vitreo::winapi::inline crypt32 {
class Crypt32Manager;  // winapi/system/crypt32/crypt32.hpp
}  // namespace vitreo::winapi::crypt32

// system/ntdll
namespace vitreo::winapi::inline ntdll {
class CriticalSectionManager;  // winapi/system/ntdll/sync/critical_section.hpp
class FileManager;  // winapi/system/ntdll/io/file.hpp
class FileMappingManager;  // winapi/system/ntdll/vm/file_mapping.hpp
class FlsManager;  // winapi/system/ntdll/thread/fiber_fls.hpp
class HeapManager;  // winapi/system/ntdll/heap/heap.hpp
struct LoadedModuleSnapshot;  // winapi/system/ntdll/loader/module_snapshot.hpp
class ModuleManager;  // winapi/system/ntdll/loader/module.hpp
class NtdllExtManager;  // winapi/system/ntdll/ntdll_ext.hpp
struct OverlappedIoTraceEvent;  // winapi/system/ntdll/io/file.hpp
struct SyncEvent;  // winapi/system/ntdll/sync/sync.hpp
class SyncManager;  // winapi/system/ntdll/sync/sync.hpp
class ThreadManager;  // winapi/system/ntdll/thread/thread.hpp
class TlsManager;  // winapi/system/ntdll/thread/tls.hpp
class VirtualMemoryManager;  // winapi/system/ntdll/vm/memory.hpp
}  // namespace vitreo::winapi::ntdll

// ui/comctl32
namespace vitreo::winapi::inline comctl32 {
class ComCtl32Manager;  // winapi/ui/comctl32/comctl32.hpp
}  // namespace vitreo::winapi::comctl32

// user32
namespace vitreo::winapi::inline user32 {
class MessageSendManager;  // winapi/user32/messages/message_send.hpp
class PaintingManager;  // winapi/user32/painting/painting.hpp
class ResourceManager;  // winapi/user32/resources/resources.hpp
class WindowClassManager;  // winapi/user32/classes/window_class.hpp
class WindowManager;  // winapi/user32/windows/window.hpp
}  // namespace vitreo::winapi::user32
