// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: ole32, oleacc, shell32, shlwapi, kernelbase and the shell support DLLs

#include "winapi/system/shcore/feature_staging.hpp"
#include "winapi/com/ole32/wic.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/com/ole32/shell_item_dialogs.hpp"
#include "winapi/com/ole32/dxdiag_provider.hpp"
#include "winapi/com/ole32/wmi_instances.hpp"
#include "winapi/com/ole32/wmi_provider.hpp"
#include "winapi/kernel32/system/virtual_firmware.hpp"
#include "winapi/kernel32/filesystem/volume_names.hpp"
#include "winapi/networking/iphlpapi/host_interfaces.hpp"
#include "winapi/system/setupapi/setupapi.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "core/cpu/cpuid_synth.hpp"
#include <sys/sysctl.h>
#include <ctime>
#include "winapi/common/display_device_identity.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/nt_system_basic_info.hpp"
#include "winapi/system/ntdll/nt_system_process_information.hpp"
#include "core/pe/os_version.hpp"
#include "platform/host_hardware.hpp"
#include "dll_registry_internal.hpp"
#include "core/base/graphics_shared_switches.hpp"
#include "winapi/system/shell32/app_user_model_id.hpp"

#include "ipc/hwnd_registry.hpp"

#include "windowing/cocoa/cocoa_bridge.hpp"
#include "winapi/msvcrt/runtime/cxx_eh.hpp"
#include "winapi/ui/oleacc/oleacc.hpp"
#include "winapi/system/shlwapi/shlwapi.hpp"
#include "winapi/ui/comdlg32/comdlg32.hpp"
#include "winapi/ui/comdlg32/comdlg32_guest_ui.hpp"
#include "winapi/ui/oledlg/oledlg.hpp"
#include "winapi/networking/mpr/mpr.hpp"
#include "winapi/networking/urlmon/urlmon.hpp"
#include "winapi/system/credui/credui.hpp"
#include "winapi/system/cryptui/cryptui.hpp"
#include "winapi/system/esent/esent.hpp"
#include "winapi/system/imagehlp/imagehlp.hpp"

#include <cctype>
#include <cstdlib>
#include <optional>
#include "winapi/system/shell32/shell_association.hpp"
#include <atomic>
#include <cstdio>
#include <string>
#include <unordered_set>

namespace vitreo::cli {

namespace {

/// IDxDiagProvider's machine facts, each from the Vitreo source that answers
/// the matching Win32 API, so dxdiagn agrees with the rest of the system.
bool collect_dxdiag_facts(RuntimeContext& ctx, winapi::Marshaler& m,
                          winapi::DxDiagHostFacts& f) {
    auto& reg = ctx.registry;
    const auto read = [&](const wchar_t* path, const wchar_t* name) -> std::optional<capsule::RegValue> {
        auto key = reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, false);
        if (key.is_err()) return std::nullopt;
        auto value = reg.query_value(key.value(), name);
        reg.close_key(key.value());
        if (value.is_err()) return std::nullopt;
        return value.value();
    };
    const auto text = [&](const wchar_t* path, const wchar_t* name) {
        const auto v = read(path, name);
        if (!v || (v->type != capsule::RegType::Sz && v->type != capsule::RegType::ExpandSz)) {
            return std::string();
        }
        const auto& w = std::get<std::wstring>(v->data);
        std::string out;
        for (const wchar_t c : w) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        return out;
    };
    const auto dword = [&](const wchar_t* path, const wchar_t* name) -> u32 {
        const auto v = read(path, name);
        return v && v->type == capsule::RegType::Dword ? std::get<u32>(v->data) : 0u;
    };

    // GlobalMemoryStatusEx, through its own implementation.
    const GuestAddr status = ctx.com_mgr.co_task_mem_alloc_guest(64);
    if (status == 0) return false;
    (void)m.write_u32(status, 64);
    const bool memory_ok = ctx.sysinfo_mgr.global_memory_status_ex(status, m);
    f.total_phys_bytes = m.memory().read_u64(status + 8).value_or(0);
    f.total_page_file_bytes = m.memory().read_u64(status + 24).value_or(0);
    f.avail_page_file_bytes = m.memory().read_u64(status + 32).value_or(0);
    ctx.com_mgr.co_task_mem_free_guest(status);
    if (!memory_ok) return false;
    // GetPhysicallyInstalledSystemMemory's source.
    f.installed_memory_bytes = platform::host_hardware().memory.total_bytes;
    f.computer_name = ctx.sysinfo_mgr.get_computer_name();
    // GetWindowsDirectory (kernel32 environment_ext.cpp).
    f.windows_directory = "C:\\Windows";
    if (const auto& facts = winapi::ntdll::system_basic_facts_source()) {
        f.logical_processors = facts(m.cpu_is_64bit()).number_of_processors;
    }
    f.system_dpi = ctx.u32_ext_mgr.system_dpi();
    f.ui_language = ctx.locale_str_mgr.get_user_default_ui_language();
    f.user_locale = ctx.locale_str_mgr.get_user_default_lcid();
    const wchar_t* cpu = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
    f.processor_name = text(cpu, L"ProcessorNameString");
    f.processor_mhz = dword(cpu, L"~MHz");
    const wchar_t* bios = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    f.system_manufacturer = text(bios, L"SystemManufacturer");
    f.system_product_name = text(bios, L"SystemProductName");
    f.bios_version = text(bios, L"BIOSVersion");
    const wchar_t* nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    f.product_name = text(nt, L"ProductName");
    f.current_build = text(nt, L"CurrentBuild");
    f.ubr = dword(nt, L"UBR");
    f.build_lab = text(nt, L"BuildLab");
    f.csd_version = text(nt, L"CSDVersion");
    f.system_file_build = pe::kOsBuildNumber;
    f.system_file_revision = pe::kOsBuildRevision;

    // The one DXGI adapter, as IDXGIAdapter::GetDesc describes it.
    const auto adapter = ctx.dxgi_mgr.adapter_info();
    winapi::DxDiagAdapterFacts a;
    a.description = adapter.description;
    a.vendor_id = adapter.vendor_id;
    a.device_id = adapter.device_id;
    a.subsystem_id = adapter.subsystem_id;
    a.revision = adapter.revision;
    a.dedicated_video_memory = adapter.dedicated_video_memory;
    a.dedicated_system_memory = adapter.dedicated_system_memory;
    a.shared_system_memory = adapter.shared_system_memory;
    // The UMD version DXGI's CheckInterfaceSupport reports
    // (dxgi_adapter.cpp dxgi_umd_driver_version).
    namespace identity = winapi::display_device_identity;
    a.driver_version = identity::adapter_identity().driver_version.value_or(
        identity::DEFAULT_DRIVER_VERSION);
    if (const char* spec = switches::graphics_shared::dxgi_driver_version.read_now()) {
        if (const auto parsed = identity::parse_driver_version(spec)) a.driver_version = *parsed;
    }
    // D3D12 never reports D3D_FEATURE_LEVEL_12_2 (d3d12_caps.hpp max_feature_level).
    a.dx12_ultimate = false;
    a.provider_name = identity::DRIVER_PROVIDER_NAME;
    a.dac_type = identity::DRIVER_DAC_TYPE;
    a.driver_date = identity::driver_date_filetime();
    if (a.driver_date != 0) {
        const time_t when = static_cast<time_t>(a.driver_date / 10'000'000ull - 11644473600ull);
        struct tm local {};
        localtime_r(&when, &local);
        a.driver_date_utc_offset_minutes = static_cast<i32>(local.tm_gmtoff / 60);
    }
    if (!a.description.empty()) f.adapters.push_back(std::move(a));
    return true;
}


/// A process's command line from its RTL_USER_PROCESS_PARAMETERS (PEB
/// ProcessParameters 0x20 / 0x10, CommandLine 0x70 / 0x40), where Windows'
/// provider reads it. nullopt when the process does not let itself be read.
std::optional<std::u16string> process_command_line(RuntimeContext& ctx, winapi::Marshaler& m,
                                                   const winapi::ntdll::NtSystemProcess& process) {
    if (process.host_pid == 0) return std::nullopt;
    const pid_t pid = static_cast<pid_t>(process.host_pid);
    GuestAddr peb = 0;
    bool is_64bit = m.cpu_is_64bit();
    if (process.current) {
        peb = ctx.module_mgr.main_peb();
    } else {
        // A process still loading its image has no endpoint yet.
        if (!ipc::remote_process_endpoint_available(pid)) return std::nullopt;
        const auto metadata = ctx.k32_ext_mgr.guest_process_metadata_for(process.image_path);
        if (!metadata) return std::nullopt;
        peb = metadata->peb_address;
        is_64bit = metadata->is_64bit;
    }
    if (peb == 0) return std::nullopt;
    const auto read = [&](GuestAddr at, std::span<Byte> bytes) {
        return process.current ? m.memory().read_bytes(at, bytes.data(), bytes.size()).is_ok()
                               : ipc::remote_read_process_memory(pid, at, bytes);
    };
    const auto pointer = [&](std::span<const Byte> bytes) {
        GuestAddr value = 0;
        std::memcpy(&value, bytes.data(), is_64bit ? 8 : 4);
        return value;
    };
    std::array<Byte, 16> raw{};
    const usize width = is_64bit ? 8 : 4;
    if (!read(peb + (is_64bit ? 0x20 : 0x10), std::span(raw).first(width))) return std::nullopt;
    const GuestAddr parameters = pointer(raw);
    // UNICODE_STRING: Length, MaximumLength, Buffer (pointer-aligned).
    if (parameters == 0 ||
        !read(parameters + (is_64bit ? 0x70 : 0x40), std::span(raw).first(2 * width))) {
        return std::nullopt;
    }
    u16 length = 0;
    std::memcpy(&length, raw.data(), 2);
    const GuestAddr buffer = pointer(std::span<const Byte>(raw).subspan(width));
    std::u16string text(length / 2, u'\0');
    if (text.empty()) return text;
    if (buffer == 0 ||
        !read(buffer, std::span(reinterpret_cast<Byte*>(text.data()), text.size() * 2))) {
        return std::nullopt;
    }
    return text;
}

/// Win32_Process's facts: NtQuerySystemInformation's process list, with each
/// process's command line.
std::vector<winapi::WmiProcessFacts> collect_wmi_processes(RuntimeContext& ctx, winapi::Marshaler& m) {
    const auto wide = [](const std::string& utf8) {
        const std::vector<u16> units = winapi::utf8_to_utf16(utf8);
        return std::u16string(units.begin(), units.end());
    };
    std::vector<winapi::WmiProcessFacts> out;
    for (const auto& process : winapi::ntdll::list_system_processes()) {
        winapi::WmiProcessFacts p;
        p.process_id = process.process_id;
        p.parent_process_id = process.parent_process_id;
        p.session_id = process.session_id;
        p.name = wide(process.image_name);
        if (!process.image_path.empty()) p.executable_path = wide(process.image_path);
        p.command_line = process_command_line(ctx, m, process);
        if (process.creation_time > kFiletimeUnixEpochTicks) {
            const std::time_t created = static_cast<std::time_t>(
                (process.creation_time - kFiletimeUnixEpochTicks) / 10000000ull);
            std::tm local{};
            localtime_r(&created, &local);
            p.creation_offset_minutes = static_cast<i32>(local.tm_gmtoff / 60);
            p.creation_local_100ns = process.creation_time +
                                     static_cast<u64>(static_cast<i64>(local.tm_gmtoff) * 10000000);
        }
        p.kernel_time = process.kernel_time;
        p.user_time = process.user_time;
        p.thread_count = process.thread_count;
        p.page_faults = process.page_faults;
        p.base_priority = process.base_priority;
        p.handle_count = process.handle_count;
        p.working_set = process.working_set;
        p.page_file_usage = process.page_file_usage;
        p.peak_page_file_usage = process.peak_page_file_usage;
        if (process.host_pid != 0) {
            p.minimum_working_set = winapi::kernel32::kDefaultMinimumWorkingSet;
            p.maximum_working_set = winapi::kernel32::kDefaultMaximumWorkingSet;
        }
        if (process.current) {
            const auto io = ctx.file_mgr.io_counters();
            p.io = winapi::WmiProcessFacts::Io{io.read_operations, io.write_operations,
                                               io.other_operations, io.read_bytes,
                                               io.write_bytes, io.other_bytes};
        }
        out.push_back(std::move(p));
    }
    return out;
}

/// The machine facts WMI's instances are built from, each from the Vitreo
/// source that answers the matching Win32 API (wmi_instances.hpp).
bool collect_wmi_facts(RuntimeContext& ctx, winapi::Marshaler& m, winapi::WmiHostFacts& f) {
    auto& reg = ctx.registry;
    const auto read = [&](const wchar_t* path, const wchar_t* name) -> std::optional<capsule::RegValue> {
        auto key = reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, false);
        if (key.is_err()) return std::nullopt;
        auto value = reg.query_value(key.value(), name);
        reg.close_key(key.value());
        if (value.is_err()) return std::nullopt;
        return value.value();
    };
    const auto wide = [](const std::wstring& w) {
        std::u16string out;
        for (const wchar_t c : w) out.push_back(static_cast<char16_t>(c));
        return out;
    };
    const auto text = [&](const wchar_t* path, const wchar_t* name) -> std::optional<std::u16string> {
        const auto v = read(path, name);
        if (!v || (v->type != capsule::RegType::Sz && v->type != capsule::RegType::ExpandSz)) return std::nullopt;
        return wide(std::get<std::wstring>(v->data));
    };
    const auto dword = [&](const wchar_t* path, const wchar_t* name) -> std::optional<u32> {
        const auto v = read(path, name);
        if (!v || v->type != capsule::RegType::Dword) return std::nullopt;
        return std::get<u32>(v->data);
    };

    // Identity.
    f.computer_name = winapi::wmi::widen(ctx.sysinfo_mgr.get_computer_name());
    f.dns_host_name = winapi::wmi::widen(ctx.sysinfo_mgr.get_dns_host_name());
    f.user_name = f.computer_name + u"\\" + wide(winapi::SecurityStubs::user_name());
    const wchar_t* nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    f.registered_owner = text(nt, L"RegisteredOwner").value_or(u"");
    f.registered_organization = text(nt, L"RegisteredOrganization");
    f.product_id = text(nt, L"ProductId").value_or(u"");
    f.product_name = text(nt, L"ProductName").value_or(u"Windows 10 Pro");
    f.csd_version = text(nt, L"CSDVersion").value_or(u"");
    if (const auto installed = dword(nt, L"InstallDate")) {
        f.install_time_100ns = filetime_from_unix_seconds(i64{*installed});
    }
    f.major = pe::kOsMajorVersion;
    f.minor = pe::kOsMinorVersion;
    f.build = pe::kOsBuildNumber;
    f.product_type = pe::kOsProductType;
    // OSVERSIONINFOEX wSuiteMask (VER_SUITE_SINGLEUSERTS) and the
    // ProductOptions ProductSuite WMI reports as OSProductSuite / SuiteMask.
    f.suite_mask = pe::kOsSuiteMask | 0x10u;  // VER_SUITE_TERMINAL, as KUSER_SHARED_DATA reports
    f.product_suite = pe::kOsSuiteMask;
    f.sku = 0x30;  // GetProductInfo: PRODUCT_PROFESSIONAL
    f.locale = ctx.locale_str_mgr.get_user_default_lcid();
    f.ui_language = ctx.locale_str_mgr.get_user_default_ui_language();
    f.mui_languages = {u"en-US"};
    f.dpi = ctx.u32_ext_mgr.system_dpi();

    // Time: the host's zone, as GetTimeZoneInformation derives it.
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    f.current_bias_minutes = static_cast<i32>(-local.tm_gmtoff / 60);
    f.daylight_in_effect = local.tm_isdst > 0;
    {
        std::tm jan{}, jul{};
        std::time_t t = now;
        localtime_r(&t, &jan);
        jan.tm_mon = 0; jan.tm_mday = 15; jan.tm_isdst = -1;
        jul = jan; jul.tm_mon = 6;
        std::time_t tj = std::mktime(&jan), tl = std::mktime(&jul);
        std::tm a{}, b{};
        localtime_r(&tj, &a);
        localtime_r(&tl, &b);
        f.dst_enabled = a.tm_gmtoff != b.tm_gmtoff;
        f.bias_minutes = static_cast<i32>(-std::min(a.tm_gmtoff, b.tm_gmtoff) / 60);
    }
    const auto to_local_filetime = [&](std::time_t t, long usec) {
        return (static_cast<u64>(t + local.tm_gmtoff) * 10000000ull) + static_cast<u64>(usec) * 10 +
               kFiletimeUnixEpochTicks;
    };
    f.local_time_100ns = to_local_filetime(now, 0);
    timeval boot{};
    size_t boot_size = sizeof(boot);
    if (::sysctlbyname("kern.boottime", &boot, &boot_size, nullptr, 0) == 0 && boot.tv_sec != 0) {
        f.boot_time_100ns = to_local_filetime(boot.tv_sec, boot.tv_usec);
    }

    // Memory (GlobalMemoryStatusEx).
    const GuestAddr status = ctx.com_mgr.co_task_mem_alloc_guest(64);
    if (status == 0) return false;
    (void)m.write_u32(status, 64);
    const bool memory_ok = ctx.sysinfo_mgr.global_memory_status_ex(status, m);
    f.total_phys = m.memory().read_u64(status + 8).value_or(0);
    f.avail_phys = m.memory().read_u64(status + 16).value_or(0);
    f.total_page_file = m.memory().read_u64(status + 24).value_or(0);
    f.avail_page_file = m.memory().read_u64(status + 32).value_or(0);
    ctx.com_mgr.co_task_mem_free_guest(status);
    if (!memory_ok) return false;
    // ullTotalVirtual of a 64-bit process: the provider (WmiPrvSE) is 64-bit.
    f.total_virtual = 0x7FFFFFFE0000ull;

    // Processes. NumberOfProcesses counts the Idle process and System too.
    f.processes = collect_wmi_processes(ctx, m);
    f.number_of_processes = static_cast<u32>(f.processes.size());

    // Processor.
    if (const auto& facts = winapi::ntdll::system_basic_facts_source()) {
        f.logical_processors = facts(true).number_of_processors;
    }
    const wchar_t* cpu = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
    f.cpu_identifier = text(cpu, L"Identifier").value_or(u"");
    f.cpu_vendor = text(cpu, L"VendorIdentifier").value_or(u"");
    f.cpu_name = text(cpu, L"ProcessorNameString").value_or(u"");
    f.cpu_mhz = dword(cpu, L"~MHz").value_or(0);
    {
        u32 eax = 0, ebx = 0, ecx = 0, edx = 0;
        cpu::ops::synth_cpuid(1, 0, true, eax, ebx, ecx, edx);
        f.processor_level = (eax >> 8) & 0xF;
        if (f.processor_level == 0xF) f.processor_level += (eax >> 20) & 0xFF;
        f.hypervisor_present = (ecx >> 31) & 1;
        f.vmx = (ecx >> 5) & 1;
    }

    // Firmware.
    const auto table = winapi::virtual_firmware::smbios_table();
    f.smbios.assign(table.begin(), table.end());
    f.smbios_major = winapi::virtual_firmware::kSmbiosMajor;
    f.smbios_minor = winapi::virtual_firmware::kSmbiosMinor;
    if (const auto v = read(L"HARDWARE\\DESCRIPTION\\System", L"SystemBiosVersion")) {
        if (v->type == capsule::RegType::MultiSz) {
            for (const auto& item : std::get<std::vector<std::wstring>>(v->data)) f.system_bios_version.push_back(wide(item));
        } else if (v->type == capsule::RegType::Sz) {
            f.system_bios_version.push_back(wide(std::get<std::wstring>(v->data)));
        }
    }

    // Display adapter: what IDXGIAdapter::GetDesc and the output report.
    const auto adapter = ctx.dxgi_mgr.adapter_info();
    if (!adapter.description.empty()) {
        winapi::WmiAdapterFacts a;
        a.name = winapi::wmi::widen(adapter.description);
        a.dedicated_video_memory = adapter.dedicated_video_memory;
        namespace identity = winapi::display_device_identity;
        a.driver_version = identity::adapter_identity().driver_version.value_or(identity::DEFAULT_DRIVER_VERSION);
        a.pnp_device_id = identity::INSTANCE_ID_W;
        a.provider_name = winapi::wmi::widen(identity::DRIVER_PROVIDER_NAME);
        a.dac_type = winapi::wmi::widen(identity::DRIVER_DAC_TYPE);
        a.inf_path = winapi::wmi::widen(identity::DRIVER_INF_PATH);
        a.inf_section = winapi::wmi::widen(identity::DRIVER_INF_SECTION);
        a.driver_date = identity::driver_date_filetime();
        const auto outputs = ctx.dxgi_mgr.output_infos();
        if (!outputs.empty()) {
            const auto [w, h] = winapi::dxgi::output_native_size(outputs.front());
            a.width = w;
            a.height = h;
            a.refresh_hz = static_cast<u32>(outputs.front().refresh_rate_hz + 0.5);
            a.bits_per_pixel = outputs.front().bits_per_color * 4;
        }
        f.adapters.push_back(std::move(a));
    }

    // Drives: GetLogicalDrives / GetDriveType / GetVolumeInformation / GetDiskFreeSpaceEx.
    for (const char letter : ctx.vfs.mounted_drives()) {
        const std::string root = std::string(1, letter) + ":\\";
        winapi::WmiDriveFacts d;
        d.letter = letter;
        d.drive_type = ctx.sysinfo_mgr.get_drive_type_w(root);
        capsule::VolumeInfo volume{};
        auto resolved = ctx.vfs.resolve_components(root);
        if (resolved.is_ok() && resolved.value().first->volume_info(volume)) {
            d.label = winapi::wmi::widen(volume.label);
            d.filesystem = winapi::wmi::widen(volume.filesystem_name);
            d.max_component_length = volume.max_component_length;
            d.filesystem_flags = volume.filesystem_flags;
            d.bytes_per_cluster = volume.sectors_per_cluster * volume.bytes_per_sector;
            d.total_bytes = volume.total_bytes;
            d.free_bytes = volume.free_bytes;
        } else {
            d.filesystem = u"NTFS";
        }
        if (auto st = ctx.vfs.stat(root); st.is_ok()) d.serial = static_cast<u32>(st.value().volume_id);
        d.system_drive = letter == 'C';
        if (auto guid = winapi::volume_guid_path_for_drive(ctx.vfs, letter)) {
            d.volume_guid_path = winapi::wmi::widen(*guid);
        }
        f.drives.push_back(std::move(d));
    }

    // \\.\PhysicalDrive0.
    const auto& disk = platform::host_hardware().disk;
    if (disk.size_bytes != 0 && disk.block_bytes != 0) {
        winapi::WmiHostFacts::Disk d;
        d.model = winapi::wmi::widen(disk.product);
        d.serial = winapi::wmi::widen(disk.serial);
        d.firmware = winapi::wmi::widen(disk.revision);
        d.size_bytes = disk.size_bytes;
        d.bytes_per_sector = disk.block_bytes;
        // storport presents NVMe and SATA disks as SCSI (both measured machines' NVMe disks).
        if (disk.bus == platform::HostDiskBus::Usb) d.interface_type = u"USB";
        else if (disk.bus == platform::HostDiskBus::Nvme || disk.bus == platform::HostDiskBus::Sata) d.interface_type = u"SCSI";
        d.partitions = winapi::system_disk_partitions(d.size_bytes, d.bytes_per_sector, f.drives);
        f.disks.push_back(std::move(d));
    }

    // Network adapters: the interfaces GetIfTable2 lists, without loopback.
    {
        namespace iphlp = winapi::iphlp;
        const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Identity);
        const auto connections = iphlp::adapter_order(snapshot);
        for (const auto& i : snapshot.interfaces) {
            if (i.loopback) continue;
            winapi::WmiNetAdapterFacts a;
            a.if_index = i.index;
            a.if_type = i.if_type;
            a.description = winapi::wmi::widen(i.description);
            a.friendly_name = winapi::wmi::widen(i.friendly_name);
            a.guid = winapi::wmi::widen(iphlp::format_guid_braced(i.guid));
            a.mac = i.mac;
            a.link_speed = i.link_speed;
            // Every physical adapter is a network connection, cabled or not.
            a.connection = i.hardware || std::find(connections.begin(), connections.end(), &i) != connections.end();
            a.up = i.oper_status == 1;  // IfOperStatusUp
            a.hardware = i.hardware;
            f.net_adapters.push_back(std::move(a));
        }
    }

    // Devnodes: the tree SetupAPI and cfgmgr32 report.
    for (const auto& dev : winapi::present_devices({}, ctx.gamepad_catalog)) {
        winapi::WmiPnpFacts p;
        p.instance_id = winapi::wmi::widen(dev.instance_id);
        p.class_guid = winapi::wmi::widen(dev.class_guid);
        p.class_name = winapi::wmi::widen(dev.class_name);
        p.description = winapi::wmi::widen(dev.description);
        p.friendly_name = winapi::wmi::widen(dev.friendly_name);
        p.manufacturer = winapi::wmi::widen(dev.manufacturer);
        for (const auto& id : dev.hardware_ids) p.hardware_ids.push_back(winapi::wmi::widen(id));
        p.problem = dev.problem;
        f.pnp_devices.push_back(std::move(p));
    }
    return true;
}

} // namespace

void register_shell_ole_dlls(RuntimeContext& ctx, winapi::DllExports& kernelbase) {
    auto& reg = ctx.thunk_registry;

    // -- ole32.dll --
    {
        ctx.com_mgr.set_thunk_registry(&ctx.thunk_registry);
        const GuestAddr com_scratch = reserve_scratch_region(
            ctx.vmm, "ole32 COM", winapi::ComCoreManager::COM_SCRATCH_BASE,
            winapi::ComCoreManager::COM_SCRATCH_SIZE);
        if (com_scratch != 0) ctx.com_mgr.set_scratch_base(com_scratch);
        ctx.com_mgr.set_vfs(&ctx.vfs);
        winapi::wic_bind_file_manager(ctx.com_mgr, ctx.file_mgr);
        ctx.com_mgr.set_cocoa_bridge(&ctx.cocoa_bridge);
        ctx.com_mgr.set_sync_manager(&ctx.sync_mgr);
        ctx.com_mgr.set_message_send(&ctx.msgsend_mgr);
        ctx.com_mgr.set_registry(&ctx.registry);
        ctx.com_mgr.set_environment_lookup([&ctx](std::string_view name) -> std::optional<std::string> {
            auto v = ctx.env_mgr.get_variable(name);
            if (v.is_err()) return std::nullopt;
            return v.value();
        });
        ctx.com_mgr.set_module_manager(&ctx.module_mgr);
        ctx.com_mgr.set_dxdiag_facts_provider(
            [&ctx](winapi::Marshaler& m, winapi::DxDiagHostFacts& facts) {
                return collect_dxdiag_facts(ctx, m, facts);
            });
        ctx.com_mgr.set_wmi_instances_provider(
            [&ctx](winapi::Marshaler& m, std::u16string_view ns, winapi::WmiSnapshot& snap) {
                winapi::WmiHostFacts facts;
                if (!collect_wmi_facts(ctx, m, facts)) return false;
                snap.server = facts.computer_name;
                snap.instances = winapi::build_wmi_instances(facts, ns);
                return true;
            });
        // IsWindow, for SHGetPropertyStoreForWindow's writes: this process's
        // windows, or a peer's published one (its store is shared).
        ctx.com_mgr.set_window_exists([&ctx](u32 hwnd) {
            return ctx.hwnd_mgr.is_valid(hwnd) || ipc::hwnd_registry_is_window(hwnd);
        });
        // Structured storage (StgCreateDocfile / IStorage / IStream) is part
        // of ole32.dll, so its exports merge into the same table.
        ctx.storage_mgr.set_vfs(&ctx.vfs);
        ctx.storage_mgr.set_thunk_registry(&ctx.thunk_registry);
        ctx.storage_mgr.set_com_core(&ctx.com_mgr);
        // Guest-visible memory for the IStorage/IStream objects and vtables.
        ctx.vmm.virtual_alloc(winapi::OLE_STORAGE_SCRATCH_BASE,
                              winapi::OLE_STORAGE_SCRATCH_SIZE,
                              0x3000 /*MEM_COMMIT|MEM_RESERVE*/,
                              0x04   /*PAGE_READWRITE*/);
        // Holds re-materialised objects for `throw;` -- the original lives in
        // the frame being unwound and does not survive the catch block.
        ctx.vmm.virtual_alloc(winapi::CXX_RETHROW_SCRATCH_BASE,
                              winapi::CXX_RETHROW_SCRATCH_SIZE,
                              0x3000 /*MEM_COMMIT|MEM_RESERVE*/,
                              0x04   /*PAGE_READWRITE*/);
        auto ole_exports = winapi::create_com_core_thunks(ctx.com_mgr);
        for (auto& entry : winapi::create_storage_thunks(ctx.storage_mgr).entries) {
            ole_exports.entries.push_back(std::move(entry));
        }
        (void)reg.register_dll("ole32.dll", std::move(ole_exports));
    }

    // -- windowscodecs.dll --
    // WIC is a System32 DLL on every Windows install; its coclasses live in
    // ole32's COM core (wic.cpp), this is the module and its exports.
    (void)reg.register_dll("windowscodecs.dll",
                           winapi::create_windowscodecs_thunks(ctx.com_mgr));

    // -- oleacc.dll --
    {
        auto oleacc_exports = winapi::create_oleacc_thunks(ctx.hwnd_mgr);
        (void)reg.register_dll("oleacc.dll", std::move(oleacc_exports));
    }

    // -- shell32.dll --
    {
        auto shell_exports = winapi::create_shell_path_thunks(ctx.shell_mgr);
        {
            // Audit completions. Shell item parsing needs the namespace; the notification state is a real query this host can answer.
            winapi::DllExports audit;
            audit.entries.push_back({"SHCreateItemFromParsingName", 0,
                [&ctx](winapi::Marshaler& m) {
                    m.set_return(ctx.com_mgr.item_dialogs().create_item_from_parsing_name(m));
                }, 16});
            // SHGetKnownFolderIDList / SHGetKnownFolderItem /
            // SHCreateItemFromIDList (Learn; measured by
            // wine_staples_batch2_probe, x86 = x64): a NULL out pointer is
            // E_INVALIDARG, KF_FLAG_ALIAS_ONLY is E_INVALIDARG with the out
            // pointer untouched, an unregistered KNOWNFOLDERID is
            // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) with NULL stored, a
            // NULL PIDL is E_INVALIDARG, an interface other than IUnknown /
            // IShellItem(2) E_NOINTERFACE. hToken -1 (the Default User
            // profile) fails loudly as SHGetFolderLocation does.
            const auto known_folder = [&ctx](winapi::Marshaler& m, const char* api,
                                             std::string& location) -> u32 {
                const GuestAddr rfid = m.arg_ptr(0);
                const u32 flags = m.arg32(1);
                const u64 token = m.arg(2);
                constexpr u32 KF_FLAG_ALIAS_ONLY = 0x80000000u;
                if ((flags & KF_FLAG_ALIAS_ONLY) != 0) return 0x80070057u;
                u8 guid[16]{};
                if (rfid == 0 || m.memory().read_bytes(rfid, guid, 16).is_err()) return 0x80070057u;
                const bool default_user = m.cpu_is_64bit() ? token == ~0ull
                                                           : static_cast<u32>(token) == 0xFFFFFFFFu;
                if (default_user) {
                    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
                    if (!reported.test_and_set()) {
                        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!%s: hToken -1 "
                                             "(Default User profile)\n", api);
                    }
                    return 0x80004001u;
                }
                return ctx.shell_mgr.known_folder_shell_path(guid, flags, m.cpu_is_64bit(), location);
            };
            // HRESULT SHGetKnownFolderIDList(REFKNOWNFOLDERID, DWORD, HANDLE, PIDLIST_ABSOLUTE*)
            audit.entries.push_back({"SHGetKnownFolderIDList", 0,
                [known_folder, &ctx](winapi::Marshaler& m) {
                    const GuestAddr out = m.arg_ptr(3);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    if ((m.arg32(1) & 0x80000000u) != 0) { m.set_return(0x80070057u); return; }
                    (void)m.write_ptr(out, 0);
                    std::string location;
                    const u32 hr = known_folder(m, "SHGetKnownFolderIDList", location);
                    if (hr != 0) { m.set_return(hr); return; }
                    const GuestAddr pidl = ctx.shell_mgr.pidl_for_shell_path(location);
                    if (pidl == 0) { m.set_return(0x8007000Eu); return; }
                    (void)m.write_ptr(out, pidl);
                    m.set_return(0u);
                }, 16});
            // HRESULT SHGetKnownFolderItem(REFKNOWNFOLDERID, KNOWN_FOLDER_FLAG,
            //                              HANDLE, REFIID, void**)
            audit.entries.push_back({"SHGetKnownFolderItem", 0,
                [known_folder, &ctx](winapi::Marshaler& m) {
                    const GuestAddr iid = m.arg_ptr(3);
                    const GuestAddr out = m.arg_ptr(4);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    if ((m.arg32(1) & 0x80000000u) != 0) { m.set_return(0x80070057u); return; }
                    (void)m.write_ptr(out, 0);
                    std::string location;
                    const u32 hr = known_folder(m, "SHGetKnownFolderItem", location);
                    if (hr != 0) { m.set_return(hr); return; }
                    m.set_return(ctx.com_mgr.item_dialogs().create_item_for_location(m, location, iid, out));
                }, 20});
            // HRESULT SHCreateItemFromIDList(PCIDLIST_ABSOLUTE, REFIID, void**)
            audit.entries.push_back({"SHCreateItemFromIDList", 0,
                [&ctx](winapi::Marshaler& m) {
                    const GuestAddr pidl = m.arg_ptr(0);
                    const GuestAddr iid = m.arg_ptr(1);
                    const GuestAddr out = m.arg_ptr(2);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    (void)m.write_ptr(out, 0);
                    if (pidl == 0) { m.set_return(0x80070057u); return; }
                    std::string location;
                    if (!ctx.shell_mgr.path_for_pidl(pidl, location)) {
                        // The empty PIDL (the namespace root) and PIDLs this
                        // shell did not make have no location here.
                        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
                        if (!reported.test_and_set()) {
                            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHCreateItemFromIDList: "
                                                 "the desktop root or a foreign ITEMIDLIST\n");
                        }
                        m.set_return(0x80004001u);
                        return;
                    }
                    m.set_return(ctx.com_mgr.item_dialogs().create_item_for_location(m, location, iid, out));
                }, 12});
            // HRESULT SHCreateShellItemArrayFromIDLists(UINT cidl,
            //     PCIDLIST_ABSOLUTE_ARRAY rgpidl, IShellItemArray** ppsiItemArray)
            // (Learn). Measured (gimp_misc_probe, x86 = x64): *ppsiItemArray
            // is NULL on every failure; cidl 0 or a NULL array is E_INVALIDARG,
            // a NULL PIDL in the array E_OUTOFMEMORY; the array's items are
            // the PIDLs' locations in order.
            audit.entries.push_back({"SHCreateShellItemArrayFromIDLists", 353,
                [&ctx](winapi::Marshaler& m) {
                    const u32 count = m.arg32(0);
                    const GuestAddr list = m.arg_ptr(1);
                    const GuestAddr out = m.arg_ptr(2);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    (void)m.write_ptr(out, 0);
                    if (count == 0 || list == 0) { m.set_return(0x80070057u); return; }
                    std::vector<std::string> locations;
                    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
                    for (u32 i = 0; i < count; ++i) {
                        const GuestAddr pidl = static_cast<GuestAddr>(m.read_ptr(list + i * ptr).value_or(0));
                        if (pidl == 0) { m.set_return(0x8007000Eu); return; }
                        std::string location;
                        if (!ctx.shell_mgr.path_for_pidl(pidl, location)) {
                            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
                            if (!reported.test_and_set()) {
                                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHCreateShellItemArrayFromIDLists: "
                                                     "the desktop root or a foreign ITEMIDLIST\n");
                            }
                            m.set_return(0x80004001u);
                            return;
                        }
                        locations.push_back(std::move(location));
                    }
                    m.set_return(ctx.com_mgr.item_dialogs().create_item_array_for_locations(m, locations, out));
                }, 12});
            // HRESULT SHCreateShellItem(PCIDLIST_ABSOLUTE pidlParent,
            //     IShellFolder* psfParent, PCUITEMID_CHILD pidl, IShellItem** ppsi)
            // (Learn): with no parent, pidl is absolute -- the item
            // SHCreateItemFromIDList makes. A parent (pidlParent or psfParent)
            // makes pidl a child of it.
            audit.entries.push_back({"SHCreateShellItem", 0,
                [&ctx](winapi::Marshaler& m) {
                    const GuestAddr parent_pidl = m.arg_ptr(0);
                    const GuestAddr parent_folder = m.arg_ptr(1);
                    const GuestAddr pidl = m.arg_ptr(2);
                    const GuestAddr out = m.arg_ptr(3);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    (void)m.write_ptr(out, 0);
                    if (pidl == 0) { m.set_return(0x80070057u); return; }
                    if (parent_pidl != 0 || parent_folder != 0) {
                        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
                        if (!reported.test_and_set()) {
                            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHCreateShellItem: "
                                                 "a child PIDL of pidlParent / psfParent\n");
                        }
                        m.set_return(0x80004001u);
                        return;
                    }
                    std::string location;
                    if (!ctx.shell_mgr.path_for_pidl(pidl, location)) {
                        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
                        if (!reported.test_and_set()) {
                            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHCreateShellItem: "
                                                 "the desktop root or a foreign ITEMIDLIST\n");
                        }
                        m.set_return(0x80004001u);
                        return;
                    }
                    m.set_return(ctx.com_mgr.item_dialogs().create_shell_item_for_location(m, location, out));
                }, 16});
            // HRESULT SHGetPropertyStoreForWindow(HWND, REFIID, void**):
            // the window's own property store (System.AppUserModel.*).
            audit.entries.push_back({"SHGetPropertyStoreForWindow", 0,
                [&ctx](winapi::Marshaler& m) {
                    m.set_return(ctx.com_mgr.create_window_property_store(m));
                }, 12});
            // HRESULT SHGetPropertyStoreFromParsingName(PCWSTR, IBindCtx*,
            // GETPROPERTYSTOREFLAGS, REFIID, void**).
            audit.entries.push_back({"SHGetPropertyStoreFromParsingName", 0,
                [&ctx](winapi::Marshaler& m) {
                    m.set_return(ctx.com_mgr.item_dialogs()
                                     .create_property_store_from_parsing_name(m));
                }, 20});
            audit.entries.push_back({"SHParseDisplayName", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg(0);
                    (void)m.arg(2);
                    (void)m.arg(3);
                    (void)m.arg(4);
                    if (const GuestAddr o = m.arg_ptr(1); o != 0) (void)m.write_ptr(o, 0);
                    m.set_return(0x80004001u);
                }, 20});
            audit.entries.push_back({"SHQueryUserNotificationState", 0,
                [](winapi::Marshaler& m) {
                    const GuestAddr out = m.arg_ptr(0);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    // QUNS_ACCEPTS_NOTIFICATIONS = 5: no presentation mode, no
                    // full-screen app blocking notifications on this desktop.
                    (void)m.write_u32(out, 5u);
                    m.set_return(0u);
                }, 4});
            audit.entries.push_back({"SHGetStockIconInfo", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg(0);
                    (void)m.arg(1);
                    if (const GuestAddr info = m.arg_ptr(2); info != 0)
                        (void)m.write_u32(info + 4, 0);  // hIcon = NULL
                    // Vitreo ships no stock icon set.
                    m.set_return(0x80004001u);
                }, 12});
            // void SHAddToRecentDocs(UINT uFlags, LPCVOID pv): the Recent
            // folder's shortcuts (app_user_model_id.hpp).
            audit.entries.push_back({"SHAddToRecentDocs", 0,
                [&ctx](winapi::Marshaler& m) {
                    winapi::shell::add_to_recent_docs(m, ctx.shell_mgr, ctx.vfs);
                    m.set_return(0);
                }, 8});
            merge_exports(shell_exports, std::move(audit));
        }
        (void)reg.register_dll("shell32.dll", std::move(shell_exports));
        // shfolder.dll is Windows' compatibility forwarder for the
        // SHGetFolderPath family: exactly SHGetFolderPathA (#1) and
        // SHGetFolderPathW (#2), both forwarding to shell32 (Windows 11 export
        // table). An exclusive-mode title LoadLibrary-s it by name.
        {
            winapi::DllExports shfolder;
            for (auto& e : winapi::create_shell_path_thunks(ctx.shell_mgr).entries) {
                if (e.name == "SHGetFolderPathA") e.ordinal = 1;
                else if (e.name == "SHGetFolderPathW") e.ordinal = 2;
                else continue;
                shfolder.entries.push_back(std::move(e));
            }
            (void)reg.register_dll("shfolder.dll", std::move(shfolder));
        }
    }

    // -- shlwapi.dll --
    {
        // SHDeleteKeyA/W are registry operations, so shlwapi gets the same
        // RegistryThunks advapi32 uses rather than a private view of the
        // capsule registry.
        auto shlwapi_exports = winapi::create_shlwapi_thunks(
            &ctx.vfs, &ctx.com_mgr, &ctx.reg_thunks, &ctx.gl_mgr);
        {
            // Audit completions: path helpers are pure string work and are real; association lookup has no database behind it.
            winapi::DllExports audit;
            // PathRemoveExtension{A,W} live in shlwapi_path_extras.cpp.
            audit.entries.push_back({"PathIsNetworkPathW", 0,
                [](winapi::Marshaler& m) {
                    const GuestAddr path = m.arg_ptr(0);
                    if (path == 0) { m.set_return(0u); return; }
                    const auto c0 = m.memory().read_u16(path);
                    const auto c1 = m.memory().read_u16(path + 2);
                    if (c0.is_err() || c1.is_err()) { m.set_return(0u); return; }
                    // A UNC path, or a drive letter mapped to a share. Vitreo
                    // maps no network drives, so only UNC qualifies.
                    const bool unc = (c0.value() == u'\\' && c1.value() == u'\\') ||
                                     (c0.value() == u'/' && c1.value() == u'/');
                    m.set_return(unc ? 1u : 0u);
                }, 4});
            audit.entries.push_back({"AssocQueryStringW", 0,
                [&ctx](winapi::Marshaler& m) {
                    // HRESULT AssocQueryStringW(ASSOCF, ASSOCSTR, LPCWSTR assoc,
                    //   LPCWSTR extra, LPWSTR out, DWORD* pcchOut)
                    // pcchOut is required and counts characters including NUL.
                    // A short buffer returns HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
                    // and the required count. Unknown types are
                    // HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION) = 0x80070483.
                    (void)m.arg(0);
                    const u32 kind = static_cast<u32>(m.arg(1));
                    const auto assoc_ptr = m.arg_ptr(2);
                    (void)m.arg_ptr(3);
                    const auto out = m.arg_ptr(4);
                    const auto pcch_ptr = m.arg_ptr(5);
                    if (pcch_ptr == 0) {
                        m.set_return(0x80070057u);
                        return;
                    }
                    std::string assoc;
                    if (assoc_ptr != 0) {
                        auto read = m.read_wide_string(assoc_ptr);
                        if (read.is_ok()) assoc = std::move(read.value());
                    }
                    for (char& c : assoc) {
                        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    }
                    const bool web = assoc == "http" || assoc == "https" ||
                                     assoc == "mailto" ||
                                     assoc.rfind("http\\", 0) == 0 ||
                                     assoc.rfind("https\\", 0) == 0 ||
                                     assoc.rfind("mailto\\", 0) == 0;
                    std::string value;
                    if (!web) {
                        // A file type or ProgID: the command ShellExecute
                        // runs for it (the extra string names the verb), so
                        // the two agree (the in-box document handlers,
                        // Registry::seed_inbox_document_classes).
                        std::string verb;
                        if (const GuestAddr extra = m.arg_ptr(3); extra != 0) {
                            if (auto read = m.read_wide_string(extra); read.is_ok()) verb = read.value();
                        }
                        const winapi::ShellAssociation found =
                            assoc.empty() ? winapi::ShellAssociation{}
                                          : ctx.shell_mgr.document_association(assoc, verb);
                        std::string program, rest;
                        if (found.status == winapi::ShellAssociation::Status::Found)
                            winapi::split_association_command(found.command, program, rest);
                        if (program.empty() || (kind != 1 && kind != 2)) {
                            if (!program.empty()) {
                                static std::atomic<bool> logged{false};
                                if (!logged.exchange(true))
                                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shlwapi!AssocQueryStringW: "
                                                         "ASSOCSTR %u for a file type\n", kind);
                            }
                            (void)m.write_u32(pcch_ptr, 0);
                            m.set_return(0x80070483u);
                            return;
                        }
                        value = kind == 1 ? found.command : program;
                    }
                    const auto handler = web ? vitreo::windowing::host_http_handler()
                                             : vitreo::windowing::HostHttpHandler{};
                    if (web && handler.display_name.empty()) {
                        (void)m.write_u32(pcch_ptr, 0);
                        m.set_return(0x80070483u);
                        return;
                    }
                    if (web) switch (kind) {
                    case 1: // ASSOCSTR_COMMAND
                        value = handler.command;
                        break;
                    case 2: // ASSOCSTR_EXECUTABLE
                        value = handler.guest_executable;
                        break;
                    case 4: // ASSOCSTR_FRIENDLYAPPNAME
                        value = handler.display_name;
                        break;
                    case 20: // ASSOCSTR_PROGID
                        value = handler.display_name;
                        break;
                    default:
                        (void)m.write_u32(pcch_ptr, 0);
                        m.set_return(0x80070483u);
                        return;
                    }
                    const auto need = static_cast<u32>(value.size() + 1);
                    const u32 have = m.read_u32(pcch_ptr).value_or(0);
                    if (out == 0 || have < need) {
                        (void)m.write_u32(pcch_ptr, need);
                        m.set_return(0x8007007Au);
                        return;
                    }
                    if (m.write_wide_string(out, value.c_str()).is_err()) {
                        m.set_return(0x80070057u);
                        return;
                    }
                    (void)m.write_u32(pcch_ptr, need);
                    std::fprintf(stderr,
                                 "[vitreo] AssocQueryStringW '%s' kind=%u -> %s\n",
                                 assoc.c_str(), kind, value.c_str());
                    m.set_return(0);
                }, 24});
            merge_exports(shlwapi_exports, std::move(audit));
        }
        collect_kernelbase_surface(kernelbase, shlwapi_exports, "shlwapi.dll");
        (void)reg.register_dll("shlwapi.dll", std::move(shlwapi_exports));
    }

    // KernelBase: its own entries plus every export it shares with the DLLs
    // above (collected as each was built). A name Vitreo implements nowhere
    // stays absent, so GetProcAddress fails for it exactly as for any other
    // unimplemented export.
    (void)reg.register_dll("kernelbase.dll", std::move(kernelbase));
}

void register_shell_support_dlls(RuntimeContext& ctx) {
    auto& reg = ctx.thunk_registry;

    // -- shcore.dll (Win8.1+ DPI / process-info) --
    {
        winapi::DllExports sh;
        // HRESULT GetDpiForMonitor(HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*)
        sh.entries.push_back({"GetDpiForMonitor", 0,
            [&ctx](winapi::Marshaler& m){ ctx.u32_ext_mgr.impl_GetDpiForMonitor(m); }, 16});
        // HRESULT SetProcessDpiAwareness(PROCESS_DPI_AWARENESS value)
        sh.entries.push_back({"SetProcessDpiAwareness", 0,
            [&ctx](winapi::Marshaler& m){ ctx.u32_ext_mgr.impl_SetProcessDpiAwareness(m); }, 4});
        // HRESULT GetProcessDpiAwareness(HANDLE, PROCESS_DPI_AWARENESS*)
        sh.entries.push_back({"GetProcessDpiAwareness", 0,
            [&ctx](winapi::Marshaler& m){ ctx.u32_ext_mgr.impl_GetProcessDpiAwareness(m); }, 8});
        {
            // Audit completion: the monitor scale factor is a real query.
            winapi::DllExports audit;
            audit.entries.push_back({"GetScaleFactorForMonitor", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg(0);
                    const GuestAddr out = m.arg_ptr(1);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    // DEVICE_SCALE_FACTOR is a percentage; Vitreo presents at 100%
                    // and does its scaling in the compositor.
                    (void)m.write_u32(out, 100u);
                    m.set_return(0u);
                }, 8});
            merge_exports(sh, std::move(audit));
        }
        // Feature staging (featurestagingapi.h; feature_staging.hpp).
        merge_exports(sh, winapi::create_shcore_feature_staging_exports());
        // CommandLineToArgvW: shcore exports it too (ordinal 2, x86 and x64,
        // measured on winoracle) and api-ms-win-shcore-obsolete-l1-1-0 routes
        // to shcore; it is shell32's function (Learn CommandLineToArgvW).
        sh.forwarders.push_back({"CommandLineToArgvW", 2, "SHELL32.CommandLineToArgvW"});
        (void)reg.register_dll("shcore.dll", std::move(sh));
    }

    // -- comdlg32.dll --
    {
        // The Find / Replace and guest Font dialogs call user32 / gdi32 /
        // kernel32 through their guest exports.
        winapi::set_comdlg32_thunk_registry(&ctx.thunk_registry);
        auto comdlg_exports = winapi::create_comdlg32_thunks(&ctx.cocoa_bridge, &ctx.vfs);
        {
            // Audit completion: there is no print dialog UI.
            winapi::DllExports audit;
            audit.entries.push_back({"PrintDlgExW", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg_ptr(0);
                    m.set_return(0x80004001u);
                }, 4});
            merge_exports(comdlg_exports, std::move(audit));
        }
        (void)reg.register_dll("comdlg32.dll", std::move(comdlg_exports));
    }

    // -- oledlg.dll --
    {
        ctx.oledlg_mgr.set_thunk_registry(&ctx.thunk_registry);
        ctx.oledlg_mgr.set_registry(&ctx.registry);
        (void)reg.register_dll("oledlg.dll", winapi::create_oledlg_thunks(ctx.oledlg_mgr));
    }

    // -- version.dll --
    {
        auto ver_exports = winapi::create_version_thunks(ctx.ver_mgr);
        (void)reg.register_dll("version.dll", std::move(ver_exports));
    }

    // -- amsi.dll --
    {
        auto amsi_exports = winapi::create_amsi_thunks(ctx.amsi_mgr);
        (void)reg.register_dll("amsi.dll", std::move(amsi_exports));
    }

    // -- lz32.dll --
    {
        auto lz_exports = winapi::create_lz32_thunks(ctx.lz32_mgr);
        (void)reg.register_dll("lz32.dll", std::move(lz_exports));
    }

    // -- mpr.dll --
    {
        auto mpr_exports = winapi::create_mpr_thunks();
        (void)reg.register_dll("mpr.dll", std::move(mpr_exports));
    }

    // -- urlmon.dll --
    {
        (void)reg.register_dll(
            "urlmon.dll", winapi::create_urlmon_thunks(ctx.urlmon_mgr));
        const auto address_or_zero = [](const auto& result) {
            return result.is_ok() ? result.value() : GuestAddr{0};
        };
        winapi::UrlmonManager::MethodThunks methods{};
        methods.query_interface = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_QueryInterface"));
        methods.add_ref = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_AddRef"));
        methods.release = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_Release"));
        methods.set_security_site = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_SetSecuritySite"));
        methods.get_security_site = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_GetSecuritySite"));
        methods.map_url_to_zone = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_MapUrlToZone"));
        methods.get_security_id = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_GetSecurityId"));
        methods.process_url_action = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_ProcessUrlAction"));
        methods.query_custom_policy = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_QueryCustomPolicy"));
        methods.set_zone_mapping = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_SetZoneMapping"));
        methods.get_zone_mappings = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_Urlmon_GetZoneMappings"));
        methods.binding_query_interface = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_QueryInterface"));
        methods.binding_add_ref = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_AddRef"));
        methods.binding_release = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_Release"));
        methods.binding_abort = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_Abort"));
        methods.binding_suspend = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_Suspend"));
        methods.binding_resume = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_Resume"));
        methods.binding_set_priority = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_SetPriority"));
        methods.binding_get_priority = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_GetPriority"));
        methods.binding_get_bind_result = address_or_zero(
            reg.get_thunk_address("urlmon.dll", "_UrlmonBinding_GetBindResult"));
        for (usize slot = 0; slot < methods.uri.size(); ++slot) {
            methods.uri[slot] = address_or_zero(
                reg.get_thunk_address("urlmon.dll", winapi::kUriMethodNames[slot]));
        }
        ctx.urlmon_mgr.set_method_thunks(methods);
        // URLDownloadToFile / URLDownloadToCacheFile: files through the file
        // manager, guest strings on the process heap, the cache under
        // %LOCALAPPDATA%, the User-Agent's Post Platform tokens from the
        // registry, CoTaskMemFree for IHttpNegotiate's header strings.
        winapi::UrlmonManager::Services services;
        services.registry = &ctx.registry;
        services.task_memory = &ctx.com_task_memory_mgr;
        services.process_image_path = [&ctx] {
            return ctx.k32_ext_mgr.process_image_path(winapi::CURRENT_PROCESS_PSEUDO);
        };
        services.files = &ctx.file_mgr;
        services.heap = &ctx.heap_mgr;
        services.env = [&ctx](std::string_view name) -> std::optional<std::string> {
            auto value = ctx.env_mgr.get_variable(name);
            if (value.is_err()) return std::nullopt;
            return value.value();
        };
        services.current_directory = [&ctx] { return ctx.k32_ext_mgr.current_directory(); };
        services.user_agent_tokens = [&ctx] {
            constexpr u64 HKEY_LOCAL_MACHINE = 0x80000002ull;
            constexpr u32 KEY_READ = 0x20019;
            std::vector<std::string> tokens;
            u64 key = 0;
            if (ctx.reg_thunks.reg_open_key_ex_w(HKEY_LOCAL_MACHINE,
                    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Internet Settings\\5.0\\User Agent\\Post Platform",
                    0, KEY_READ, &key) != 0) {
                return tokens;
            }
            for (u32 index = 0;; ++index) {
                std::wstring name;
                u32 type = 0;
                u32 size = 0;
                if (ctx.reg_thunks.reg_enum_value_w(key, index, name, &type, nullptr, &size) != 0) break;
                std::string ascii;
                for (wchar_t c : name) ascii.push_back(c < 0x80 ? static_cast<char>(c) : '?');
                tokens.push_back(ascii);
            }
            (void)ctx.reg_thunks.reg_close_key(key);
            return tokens;
        };
        services.guest_export = [&ctx](std::string_view dll, std::string_view name) -> GuestAddr {
            auto address = ctx.thunk_registry.get_thunk_address(dll, name);
            return address.is_ok() ? address.value() : GuestAddr{0};
        };
        ctx.urlmon_mgr.set_services(std::move(services));
    }

    // -- credui.dll --
    {
        (void)reg.register_dll("credui.dll", winapi::create_credui_thunks());
    }

    // -- cryptui.dll --
    {
        (void)reg.register_dll("cryptui.dll", winapi::create_cryptui_thunks());
    }

    // -- esent.dll --
    {
        (void)reg.register_dll("esent.dll", winapi::create_esent_thunks());
    }

    // -- imagehlp.dll --
    {
        auto imagehlp_exports =
            winapi::create_imagehlp_thunks(ctx.imagehlp_mgr);
        (void)reg.register_dll("imagehlp.dll", std::move(imagehlp_exports));
    }
}

} // namespace vitreo::cli
