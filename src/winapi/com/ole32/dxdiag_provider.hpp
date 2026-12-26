#pragma once
/// @file dxdiag_provider.hpp
/// @brief CLSID_DxDiagProvider (dxdiagn.dll): IDxDiagProvider and the
/// IDxDiagContainer tree, served by CoCreateInstance.
///
/// Contract: dxdiag.h, Learn "IDxDiagProvider" / "IDxDiagContainer", and the
/// Windows 11 measurements in tools/oracle_probe/dxdiag_tree_probe*.expected
/// and dxdiag_devenum_edge_probe*.expected. The tree's shape (container and
/// property names, VARTYPEs, order) and its machine-independent values are
/// generated from those captures (dxdiag_schema_generated.inc); every
/// machine-specific value comes from DxDiagHostFacts.

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32 {

/// One display adapter as Vitreo's DXGI reports it (IDXGIAdapter::GetDesc).
struct DxDiagAdapterFacts {
    std::string description;
    u32 vendor_id = 0;
    u32 device_id = 0;
    u32 subsystem_id = 0;
    u32 revision = 0;
    u64 dedicated_video_memory = 0;
    u64 dedicated_system_memory = 0;
    u64 shared_system_memory = 0;
    /// The user-mode driver version DXGI reports (CheckInterfaceSupport),
    /// four 16-bit parts packed high to low.
    u64 driver_version = 0;
    /// The adapter reports D3D_FEATURE_LEVEL_12_2 (DirectX 12 Ultimate).
    bool dx12_ultimate = false;
    /// The driver package: provider, DAC type, and its date as FILETIME
    /// (00:00 UTC) with the local UTC offset in effect on that date.
    std::string provider_name;
    std::string dac_type;
    u64 driver_date = 0;
    i32 driver_date_utc_offset_minutes = 0;
};

/// The machine-specific inputs of the DxDiag tree, each from the Vitreo
/// source that already answers the matching Win32 API. Collected once per
/// IDxDiagProvider::Initialize, as dxdiagn gathers its data there.
struct DxDiagHostFacts {
    u64 installed_memory_bytes = 0;  ///< GetPhysicallyInstalledSystemMemory
    u64 total_phys_bytes = 0;        ///< GlobalMemoryStatusEx ullTotalPhys
    u64 total_page_file_bytes = 0;   ///< GlobalMemoryStatusEx ullTotalPageFile
    u64 avail_page_file_bytes = 0;   ///< GlobalMemoryStatusEx ullAvailPageFile
    std::string computer_name;       ///< GetComputerName
    std::string windows_directory;   ///< GetWindowsDirectory
    u32 logical_processors = 0;      ///< GetSystemInfo dwNumberOfProcessors
    u32 system_dpi = 96;             ///< GetDpiForSystem
    u32 ui_language = 0x0409;        ///< GetUserDefaultUILanguage
    u32 user_locale = 0x0409;        ///< GetUserDefaultLCID
    /// HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0 ProcessorNameString / ~MHz.
    std::string processor_name;
    u32 processor_mhz = 0;
    /// HKLM\HARDWARE\DESCRIPTION\System\BIOS SystemManufacturer /
    /// SystemProductName / BIOSVersion (empty when the value is absent).
    std::string system_manufacturer;
    std::string system_product_name;
    std::string bios_version;
    /// HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion.
    std::string product_name;
    std::string current_build;
    u32 ubr = 0;
    std::string build_lab;           ///< empty when the value is absent
    std::string csd_version;
    /// The version Vitreo's system modules carry (pe::kOsBuildNumber /
    /// kOsBuildRevision): ntoskrnl.exe's and dxdiagn.dll's file version.
    u32 system_file_build = 0;
    u32 system_file_revision = 0;
    std::vector<DxDiagAdapterFacts> adapters;
};

/// CoCreateInstance(CLSID_DxDiagProvider). @p claimed is false for any other
/// CLSID (the return value is then meaningless).
[[nodiscard]] u32 dxdiag_co_create_instance(ComCoreManager& mgr, Marshaler& m,
                                            const Guid& clsid, const Guid& iid,
                                            GuestAddr outer, GuestAddr ppv,
                                            bool& claimed);
[[nodiscard]] bool dxdiag_is_provider_clsid(const Guid& clsid);

/// IDxDiagProvider / IDxDiagContainer methods by vtable slot (argument 0 is
/// `this`). Exported through ole32's thunk table as Vitreo_<Interface>_<Method>;
/// public so tests can drive the objects.
enum class DxDiagInterface : u8 { IDxDiagProvider, IDxDiagContainer };
[[nodiscard]] u32 dxdiag_method(ComCoreManager& mgr, Marshaler& m, DxDiagInterface iface,
                                u32 slot);

void append_dxdiag_thunks(DllExports& exports, ComCoreManager& mgr);

} // namespace vitreo::winapi::ole32
