#pragma once
/// @file wmi_instances.hpp
/// @brief The instances each WMI namespace holds, built from the machine
/// facts Vitreo already answers the matching Win32 APIs with.
///
/// Windows' CIMWin32 provider fills these classes from SMBIOS, CPUID, the
/// registry and Win32 APIs (Learn: each property's MappingStrings qualifier;
/// the field-by-field correspondence was checked against two Windows 11
/// machines' raw SMBIOS tables, tools/oracle_probe/smbios_dump_probe.c, and
/// their wmi_contract_probe "values" output). Vitreo builds them the same way
/// from its own sources: its SMBIOS table (virtual_firmware), its registry,
/// its CPU and memory facts, its DXGI adapter and its capsule drives, so WMI
/// agrees with GetSystemFirmwareTable, RegQueryValueEx, GetSystemInfo,
/// GlobalMemoryStatusEx, IDXGIAdapter::GetDesc and GetVolumeInformation.
///
/// Volumes, mount points and partitions follow the capsule drives and
/// GetVolumeNameForVolumeMountPoint; network adapters follow iphlpapi's host
/// interfaces; Win32_PnPEntity and Win32_SoundDevice follow the SetupAPI /
/// cfgmgr32 device tree. A property whose source Vitreo does not model stays
/// NULL.

#include "winapi/com/ole32/wmi_model.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32 {

struct WmiDriveFacts {
    char letter = 'C';
    u32 drive_type = 3;  ///< GetDriveType
    std::u16string label;
    std::u16string filesystem;
    u32 serial = 0;
    u32 max_component_length = 255;
    u32 filesystem_flags = 0;
    u32 bytes_per_cluster = 0;  ///< 0 = unknown
    u64 total_bytes = 0;
    u64 free_bytes = 0;
    bool system_drive = false;
    std::u16string volume_guid_path;  ///< GetVolumeNameForVolumeMountPoint, empty = none
};

/// One host interface as GetIfTable2 / GetAdaptersAddresses report it.
struct WmiNetAdapterFacts {
    u32 if_index = 0;
    u32 if_type = 0;              ///< IFTYPE
    std::u16string description;   ///< IP_ADAPTER_ADDRESSES Description
    std::u16string friendly_name; ///< FriendlyName
    std::u16string guid;          ///< "{XXXXXXXX-...}" AdapterName
    std::vector<u8> mac;
    u64 link_speed = 0;
    bool connection = false;      ///< listed by GetAdaptersAddresses without INCLUDE_ALL_INTERFACES
    bool up = false;              ///< IfOperStatusUp
    bool hardware = false;
};

/// One partition of a physical disk (GPT layout, Learn "UEFI/GPT-based hard
/// drive partitions"); the MSR partition is not a Win32_DiskPartition.
struct WmiPartitionFacts {
    std::u16string type;  ///< "GPT: System", "GPT: Basic Data"
    u64 offset = 0, size = 0;
    bool boot = false;    ///< Bootable and BootPartition
    char letter = 0;      ///< the logical disk on it, 0 = none
};

/// A present devnode (setupapi::present_devices).
struct WmiPnpFacts {
    std::u16string instance_id, class_guid, class_name, description, friendly_name, manufacturer;
    std::vector<std::u16string> hardware_ids;
    u32 problem = 0;
};

struct WmiAdapterFacts {
    std::u16string name;  ///< IDXGIAdapter::GetDesc Description
    u64 dedicated_video_memory = 0;
    u64 driver_version = 0;  ///< packed a.b.c.d (CheckInterfaceSupport)
    std::u16string pnp_device_id;
    /// The driver package (display class key ProviderName, HardwareInformation.DacType,
    /// InfPath, InfSection, DriverDateData FILETIME).
    std::u16string provider_name, dac_type, inf_path, inf_section;
    u64 driver_date = 0;
    u32 width = 0, height = 0, refresh_hz = 0, bits_per_pixel = 32;
};

/// A process, from the source NtQuerySystemInformation's process list has.
/// An empty optional is a fact Vitreo does not have: the property is NULL.
struct WmiProcessFacts {
    u32 process_id = 0, parent_process_id = 0, session_id = 0;
    std::u16string name;  ///< the image's file name
    std::optional<std::u16string> executable_path, command_line;
    u64 creation_local_100ns = 0;     ///< local FILETIME
    i32 creation_offset_minutes = 0;  ///< local - UTC at that time
    u64 kernel_time = 0, user_time = 0;
    u32 thread_count = 0, page_faults = 0;
    i32 base_priority = 0;
    std::optional<u32> handle_count;
    u64 working_set = 0, page_file_usage = 0, peak_page_file_usage = 0;  ///< bytes
    /// GetProcessWorkingSetSize, bytes.
    std::optional<u64> minimum_working_set, maximum_working_set;
    /// GetProcessIoCounters.
    struct Io {
        u64 read_operations = 0, write_operations = 0, other_operations = 0;
        u64 read_bytes = 0, write_bytes = 0, other_bytes = 0;
    };
    std::optional<Io> io;
};

struct WmiHostFacts {
    // Identity
    std::u16string computer_name;    ///< GetComputerName
    std::u16string dns_host_name;    ///< GetComputerNameEx(ComputerNameDnsHostname)
    std::u16string workgroup = u"WORKGROUP";
    std::u16string user_name;        ///< "DOMAIN\user" of the interactive user, or empty
    std::u16string registered_owner;         ///< ...\Windows NT\CurrentVersion RegisteredOwner
    std::optional<std::u16string> registered_organization;
    std::u16string product_id;               ///< ProductId
    // Time
    i32 bias_minutes = 0;           ///< TIME_ZONE_INFORMATION Bias (UTC = local + bias)
    i32 current_bias_minutes = 0;   ///< Bias + the bias in effect now
    bool daylight_in_effect = false;
    bool dst_enabled = true;
    u64 local_time_100ns = 0;       ///< local FILETIME now
    u64 boot_time_100ns = 0;        ///< local FILETIME at boot
    std::optional<u64> install_time_100ns;
    // Memory (GlobalMemoryStatusEx)
    u64 total_phys = 0, avail_phys = 0, total_page_file = 0, avail_page_file = 0;
    u64 total_virtual = 0;  ///< ullTotalVirtual of a 64-bit process
    // Processor
    u32 logical_processors = 0;
    u32 processor_level = 6;        ///< SYSTEM_INFO wProcessorLevel
    std::u16string cpu_identifier;  ///< ...\CentralProcessor\0 Identifier
    std::u16string cpu_vendor;      ///< VendorIdentifier
    std::u16string cpu_name;        ///< ProcessorNameString
    u32 cpu_mhz = 0;                ///< ~MHz
    bool hypervisor_present = false;  ///< CPUID.1:ECX[31]
    bool vmx = false;                 ///< CPUID.1:ECX[5]
    // Firmware
    std::vector<u8> smbios;  ///< the structure table (virtual_firmware::smbios_table)
    u8 smbios_major = 0, smbios_minor = 0;
    std::vector<std::u16string> system_bios_version;  ///< HARDWARE\DESCRIPTION\System SystemBiosVersion
    // Operating system
    std::u16string product_name;  ///< CurrentVersion ProductName
    u32 major = 10, minor = 0, build = 0;
    std::u16string csd_version;
    u32 product_type = 1;   ///< VER_NT_WORKSTATION
    u32 suite_mask = 0;     ///< OSVERSIONINFOEX wSuiteMask
    u32 sku = 0;            ///< GetProductInfo
    u32 product_suite = 0;  ///< ProductOptions ProductSuite as OSProductSuite
    u32 locale = 0x0409;    ///< GetUserDefaultLCID
    u32 ui_language = 0x0409;
    u32 ansi_code_page = 1252;
    std::u16string country_code = u"1";  ///< LOCALE_ICOUNTRY
    std::vector<std::u16string> mui_languages;
    std::u16string windows_directory = u"C:\\WINDOWS";
    std::u16string system_directory = u"C:\\WINDOWS\\system32";
    std::u16string system_drive = u"C:";
    u32 number_of_processes = 0;  ///< 0 = unknown
    u32 dpi = 96;
    // Devices
    std::vector<WmiAdapterFacts> adapters;
    std::vector<WmiDriveFacts> drives;
    struct Disk {
        std::u16string model, serial, firmware;
        u64 size_bytes = 0;
        u32 bytes_per_sector = 512;
        std::u16string interface_type;  ///< "SCSI" for NVMe/SATA behind storport, "USB"
        std::vector<WmiPartitionFacts> partitions;
    };
    std::vector<Disk> disks;
    std::vector<WmiNetAdapterFacts> net_adapters;  ///< by interface index, without loopback
    std::vector<WmiPnpFacts> pnp_devices;
    std::vector<WmiProcessFacts> processes;  ///< by process ID
};

/// The partitions of the system disk: Windows Setup's UEFI layout (Learn
/// "UEFI/GPT-based hard drive partitions") with the fixed drive C: as the
/// Windows partition.
[[nodiscard]] std::vector<WmiPartitionFacts> system_disk_partitions(u64 disk_bytes, u32 bytes_per_sector,
                                                                    const std::vector<WmiDriveFacts>& drives);

/// Every instance of namespace @p ns, in class order.
[[nodiscard]] std::vector<wmi::WmiInstance> build_wmi_instances(const WmiHostFacts& facts,
                                                                std::u16string_view ns);

/// The classes Vitreo cannot enumerate (none at present): queries find no
/// instances and log UNIMPLEMENTED once.
[[nodiscard]] bool wmi_class_unmodeled(std::u16string_view cls);

/// The properties of @p cls Windows fills and Vitreo has no source for (they
/// read NULL); empty when there are none.
[[nodiscard]] std::string_view wmi_class_null_properties(std::u16string_view cls);

/// CIM_DATETIME text of a FILETIME (100 ns since 1601) with @p bias_minutes
/// offset from UTC: yyyymmddHHMMSS.mmmmmmsUUU (Learn "CIM_DATETIME").
[[nodiscard]] std::u16string cim_datetime(u64 filetime_100ns, i32 utc_offset_minutes);

} // namespace vitreo::winapi::ole32
