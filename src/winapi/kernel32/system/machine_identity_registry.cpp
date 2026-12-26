// SPDX-License-Identifier: LGPL-2.1-only
#include "platform/host_computer_name.hpp"
#include "winapi/kernel32/system/machine_identity_registry.hpp"

#include "capsule/registry/registry.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "vitreo/case_fold.hpp"

#include <cstdlib>
#include <cwchar>
#include <string>

namespace vitreo::winapi::inline kernel32 {

namespace {

using capsule::RegType;
using capsule::RegValue;

std::wstring widen(const std::string& text) { return std::wstring(text.begin(), text.end()); }

void set_text(capsule::Registry& registry, capsule::RegHandle key, const wchar_t* name, RegType type,
              const std::wstring& value) {
    (void)registry.set_value(key, name, RegValue{type, {value}});
}

void set_text_if_absent(capsule::Registry& registry, capsule::RegHandle key, const wchar_t* name, RegType type,
                        const std::wstring& value) {
    if (registry.query_value(key, name).is_ok()) return;
    set_text(registry, key, name, type, value);
}

std::string& machine_guid_storage() noexcept {
    static std::string value;
    return value;
}

/// A random (version 4, RFC 4122 variant) GUID in the registry's spelling.
std::wstring new_machine_guid() {
    unsigned char b[16];
    ::arc4random_buf(b, sizeof b);
    b[6] = static_cast<unsigned char>((b[6] & 0x0F) | 0x40);
    b[8] = static_cast<unsigned char>((b[8] & 0x3F) | 0x80);
    wchar_t text[40];
    std::swprintf(text, 40,
                  L"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
                  b[11], b[12], b[13], b[14], b[15]);
    return text;
}

} // namespace

const std::string& machine_guid() noexcept { return machine_guid_storage(); }

void publish_machine_identity(capsule::Registry& registry, const std::string& dns_host_name,
                              const EnvironmentManager& environment) {
    // Measured on Windows 11 (machine_identity_registry.expected):
    // ComputerName\ComputerName holds ComputerName (the NetBIOS name, upper
    // case) beside a legacy default value "mnmsrvc"; ActiveComputerName holds
    // ComputerName only; Tcpip\Parameters holds Hostname and NV Hostname (the
    // DNS host name, case preserved). All REG_SZ.
    const std::wstring netbios = widen(platform::netbios_name_from_dns_host(dns_host_name));
    const std::wstring dns = widen(dns_host_name);
    constexpr const wchar_t* kComputerName = L"SYSTEM\\CurrentControlSet\\Control\\ComputerName";
    if (auto key = registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                     std::wstring(kComputerName) + L"\\ComputerName", true);
        key.is_ok()) {
        set_text(registry, key.value(), L"ComputerName", RegType::Sz, netbios);
        set_text_if_absent(registry, key.value(), L"", RegType::Sz, L"mnmsrvc");
        registry.close_key(key.value());
    }
    if (auto key = registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                     std::wstring(kComputerName) + L"\\ActiveComputerName", true);
        key.is_ok()) {
        set_text(registry, key.value(), L"ComputerName", RegType::Sz, netbios);
        registry.close_key(key.value());
    }
    // The hardware profile database (hw_profile_registry_probe): CurrentConfig
    // (REG_DWORD) names the current profile's key, "Hardware Profiles\0001",
    // whose HwProfileGuid and FriendlyName (REG_SZ) are GetCurrentHwProfile's
    // answers. Windows also keeps PreferenceOrder, Aliasable, Cloned,
    // UserWaitInterval and the dock-state keys there; they are docking
    // configuration Vitreo does not model and are not published.
    constexpr const wchar_t* kIdConfigDb = L"SYSTEM\\CurrentControlSet\\Control\\IDConfigDB";
    if (auto key = registry.open_key(capsule::HKEY_LOCAL_MACHINE, kIdConfigDb, true);
        key.is_ok()) {
        (void)registry.set_value(key.value(), L"CurrentConfig",
                                 RegValue{RegType::Dword, {u32{1}}});
        registry.close_key(key.value());
    }
    if (auto key = registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                     std::wstring(kIdConfigDb) + L"\\Hardware Profiles\\0001",
                                     true);
        key.is_ok()) {
        set_text(registry, key.value(), L"HwProfileGuid", RegType::Sz,
                 std::wstring(kHwProfileGuid.begin(), kHwProfileGuid.end()));
        set_text(registry, key.value(), L"FriendlyName", RegType::Sz,
                 std::wstring(kHwProfileName.begin(), kHwProfileName.end()));
        registry.close_key(key.value());
    }
    // The installation's MachineGuid: created once, then persistent.
    if (auto key = registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                     L"SOFTWARE\\Microsoft\\Cryptography", true);
        key.is_ok()) {
        std::wstring guid;
        if (auto existing = registry.query_value(key.value(), L"MachineGuid");
            existing.is_ok() && existing.value().type == RegType::Sz) {
            if (const auto* text = std::get_if<std::wstring>(&existing.value().data))
                guid = *text;
        }
        if (guid.empty()) {
            guid = new_machine_guid();
            set_text(registry, key.value(), L"MachineGuid", RegType::Sz, guid);
        }
        machine_guid_storage() = std::string(guid.begin(), guid.end());
        registry.close_key(key.value());
    }
    if (auto key = registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                     L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters", true);
        key.is_ok()) {
        set_text(registry, key.value(), L"Hostname", RegType::Sz, dns);
        set_text(registry, key.value(), L"NV Hostname", RegType::Sz, dns);
        registry.close_key(key.value());
    }

    // Session Manager\Environment: the system half of every process's
    // environment. Names, types and %SystemRoot% forms measured on Windows 11;
    // the values agree with Vitreo's environment (Path = C:\Windows\System32;
    // C:\Windows, the capsule's DriverData, ...).
    auto env = registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                 L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", true);
    if (env.is_err()) return;
    const auto variable = [&](const char* name, const char* fallback) {
        auto value = environment.get_variable(name);
        return widen(value.is_ok() ? value.value() : std::string(fallback));
    };
    set_text_if_absent(registry, env.value(), L"ComSpec", RegType::ExpandSz, L"%SystemRoot%\\system32\\cmd.exe");
    set_text_if_absent(registry, env.value(), L"DriverData", RegType::Sz,
                       variable("DriverData", "C:\\Windows\\System32\\Drivers\\DriverData"));
    set_text_if_absent(registry, env.value(), L"OS", RegType::Sz, L"Windows_NT");
    set_text_if_absent(registry, env.value(), L"PATHEXT", RegType::Sz,
                       L".COM;.EXE;.BAT;.CMD;.VBS;.VBE;.JS;.JSE;.WSF;.WSH;.MSC");
    set_text_if_absent(registry, env.value(), L"PSModulePath", RegType::ExpandSz,
                       L"%ProgramFiles%\\WindowsPowerShell\\Modules;"
                       L"%SystemRoot%\\system32\\WindowsPowerShell\\v1.0\\Modules");
    set_text_if_absent(registry, env.value(), L"TEMP", RegType::ExpandSz, L"%SystemRoot%\\TEMP");
    set_text_if_absent(registry, env.value(), L"TMP", RegType::ExpandSz, L"%SystemRoot%\\TEMP");
    set_text_if_absent(registry, env.value(), L"USERNAME", RegType::Sz, L"SYSTEM");
    set_text_if_absent(registry, env.value(), L"windir", RegType::ExpandSz, L"%SystemRoot%");
    set_text_if_absent(registry, env.value(), L"Path", RegType::ExpandSz, L"%SystemRoot%\\system32;%SystemRoot%");
    // The machine's architecture and processors, as the host has them now.
    set_text(registry, env.value(), L"PROCESSOR_ARCHITECTURE", RegType::Sz, L"AMD64");
    set_text(registry, env.value(), L"NUMBER_OF_PROCESSORS", RegType::Sz, variable("NUMBER_OF_PROCESSORS", "1"));
    set_text(registry, env.value(), L"PROCESSOR_IDENTIFIER", RegType::Sz, variable("PROCESSOR_IDENTIFIER", ""));
    set_text(registry, env.value(), L"PROCESSOR_LEVEL", RegType::Sz, variable("PROCESSOR_LEVEL", ""));
    set_text(registry, env.value(), L"PROCESSOR_REVISION", RegType::Sz, variable("PROCESSOR_REVISION", ""));
    registry.close_key(env.value());
}

} // namespace vitreo::winapi::kernel32
