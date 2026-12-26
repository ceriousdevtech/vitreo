// SPDX-License-Identifier: LGPL-2.1-only
/// @file dxdiag_provider.cpp
/// @brief CLSID_DxDiagProvider: IDxDiagProvider and IDxDiagContainer.
///
/// Every status below is measured on Windows 11, x64 and x86 (WoW64):
/// tools/oracle_probe/dxdiag_tree_probe{,.x86}.expected (first lines) and
/// dxdiag_devenum_edge_probe{,.x86}.expected.
///   * Initialize: NULL is E_POINTER; dwSize other than sizeof(DXDIAG_INIT_PARAMS)
///     (24 on x64, 16 on x86) or dwDxDiagHeaderVersion other than
///     DXDIAG_DX9_SDK_VERSION (111) is E_INVALIDARG; calling it again is S_OK.
///   * GetRootContainer before Initialize is CO_E_NOTINITIALIZED. A NULL
///     ppInstance is not checked: Windows faults writing it, so Vitreo raises
///     the same write access violation. Each call returns a new container.
///   * Containers outlive the provider; each GetChildContainer is a new object.
///   * GetChildContainer takes a dotted path ("DxDiag_DisplayDevices.0"), a
///     trailing '.' is accepted, names are case-sensitive; a NULL name or out
///     pointer, an empty name and a missing child are E_INVALIDARG, and a
///     missing child sets *ppInstance to NULL (a NULL name leaves it alone).
///   * Enum*Names: NULL buffer, zero length or an index past the end is
///     E_INVALIDARG; a buffer too short gets the name truncated to cch-1
///     characters plus NUL and HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER).
///   * GetProp: NULL name or VARIANT, or an unknown (or dotted, or wrong-case)
///     name, is E_INVALIDARG with the VARIANT untouched; on success the old
///     VARIANT content is replaced.
///   * QueryInterface: IUnknown (the same pointer) and the object's own
///     interface; anything else E_NOINTERFACE with *ppv NULL.
///
/// Subtrees Vitreo cannot enumerate (DirectInput device trees, sound devices,
/// DirectMusic ports, DirectPlay, system devices, DirectX files, DirectShow
/// filters, logical disks) report no children and log UNIMPLEMENTED on first
/// use; DirectMusic's installation facts are E_NOTIMPL (Vitreo has no
/// DirectMusic).

#include "winapi/com/ole32/dxdiag_provider.hpp"

#include "core/cpu/cpuid_synth.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline ole32 {

namespace {

constexpr u32 kS_OK = 0;
constexpr u32 kE_INVALIDARG = 0x80070057u;
constexpr u32 kE_POINTER = 0x80004003u;
constexpr u32 kE_NOINTERFACE = 0x80004002u;
constexpr u32 kE_NOTIMPL = 0x80004001u;
constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;
constexpr u32 kE_UNEXPECTED = 0x8000FFFFu;
constexpr u32 kCO_E_NOTINITIALIZED = 0x800401F0u;
constexpr u32 kCLASS_E_NOAGGREGATION = 0x80040110u;
constexpr u32 kInsufficientBuffer = 0x8007007Au;  // ERROR_INSUFFICIENT_BUFFER
constexpr u32 kDxDiagDx9SdkVersion = 111;          // dxdiag.h DXDIAG_DX9_SDK_VERSION

constexpr u16 VT_I4 = 3, VT_BSTR = 8, VT_BOOL = 11, VT_UI4 = 19;

enum class DxDiagSource : u8 { Constant, Dynamic };
struct DxDiagPropSpec {
    std::u16string_view name;
    u16 vt;
    DxDiagSource source;
    std::u16string_view text;
    i64 number;
};

#define DXDIAG_SCHEMA
#include "winapi/com/ole32/dxdiag_schema_generated.inc"
#undef DXDIAG_SCHEMA

struct MethodRow {
    DxDiagInterface iface;
    std::string_view export_name;
    u32 slot;
    u32 stdcall_bytes;
};
constexpr MethodRow kMethods[] = {
#define DXDIAG_METHOD(iface, method, slot, bytes) \
    {DxDiagInterface::iface, "Vitreo_" #iface "_" #method, slot, bytes},
#include "winapi/com/ole32/dxdiag_schema_generated.inc"
#undef DXDIAG_METHOD
};

void unimplemented_once(const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dxdiagn!%s\n", what.c_str());
    }
}

// --- the tree --------------------------------------------------------------

struct Prop {
    std::u16string name;
    u16 vt = VT_BSTR;
    std::u16string text;
    u32 number = 0;
    /// Non-empty: GetProp fails E_NOTIMPL and logs this case.
    std::string unimplemented;
};

struct Node {
    std::u16string name;
    std::vector<Prop> props;
    std::vector<std::shared_ptr<Node>> children;
    /// Non-empty: Vitreo cannot enumerate this container's children; using
    /// them logs this case once.
    std::string unmodeled;
};

std::u16string widen(std::string_view utf8) {
    return utf8_to_utf16_lossy(utf8);
}

template <typename... Args>
std::u16string format(const char* fmt, Args... args) {
    char buffer[512];
    std::snprintf(buffer, sizeof(buffer), fmt, args...);
    return widen(buffer);
}

std::string narrow(std::u16string_view text) {
    std::string out;
    for (char16_t c : text) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return out;
}

constexpr u64 kMiB = 1024ull * 1024ull;

i64 schema_number(std::span<const DxDiagPropSpec> specs, std::u16string_view name) {
    for (const auto& s : specs) {
        if (s.name == name) return s.number;
    }
    return 0;
}

/// English language name of a LANGID's primary language, as dxdiag's
/// szLanguages* print it ("English (Regional Setting: English)").
std::u16string language_name(u32 langid) {
    switch (langid & 0x3FFu) {
    case 0x09: return u"English";
    default:
        unimplemented_once("DxDiag_SystemInfo szLanguages*: language name of LANGID " +
                           std::to_string(langid));
        return u"Unknown";
    }
}

/// The OS name dxdiag prints: the registry ProductName, with "Windows 10"
/// read as "Windows 11" from build 22000 on (measured: ProductName
/// "Windows 10 Pro", CurrentBuild 26200 -> "Windows 11 Pro").
std::u16string os_name(const DxDiagHostFacts& f) {
    std::string name = f.product_name;
    const u32 build = static_cast<u32>(std::strtoul(f.current_build.c_str(), nullptr, 10));
    if (build >= 22000 && name.rfind("Windows 10", 0) == 0) name.replace(8, 2, "11");
    return widen(name);
}

std::u16string local_time(bool localized) {
    const std::time_t now = std::time(nullptr);
    std::tm t{};
    localtime_r(&now, &t);
    static constexpr const char* kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday",
                                            "Thursday", "Friday", "Saturday"};
    static constexpr const char* kMonths[] = {"January", "February", "March", "April",
                                              "May", "June", "July", "August",
                                              "September", "October", "November",
                                              "December"};
    if (localized) {
        // en-US long date and long time: "Friday, November 13, 2026, 6:33:20 PM".
        const int hour12 = t.tm_hour % 12 == 0 ? 12 : t.tm_hour % 12;
        return format("%s, %s %d, %d, %d:%02d:%02d %s", kDays[t.tm_wday], kMonths[t.tm_mon],
                      t.tm_mday, t.tm_year + 1900, hour12, t.tm_min, t.tm_sec,
                      t.tm_hour < 12 ? "AM" : "PM");
    }
    // "11/13/2026, 18:33:20".
    return format("%d/%d/%d, %02d:%02d:%02d", t.tm_mon + 1, t.tm_mday, t.tm_year + 1900,
                  t.tm_hour, t.tm_min, t.tm_sec);
}

/// "ExtendedCPUFunctionBitmasks_0x80000009_bits32_63": that leaf's register
/// (EAX..EDX for bits 0..127) when the CPU's highest extended leaf reaches it,
/// else 0 (an Intel CPU reports all of them as 0).
u32 extended_cpu_bits(std::u16string_view name, bool is64) {
    const std::string text = narrow(name);
    const auto leaf_at = text.find("0x");
    const auto bits_at = text.find("_bits");
    if (leaf_at == std::string::npos || bits_at == std::string::npos) return 0;
    const u32 leaf = static_cast<u32>(std::strtoul(text.c_str() + leaf_at, nullptr, 16));
    const u32 low_bit = static_cast<u32>(std::strtoul(text.c_str() + bits_at + 5, nullptr, 10));
    u32 eax = 0, ebx = 0, ecx = 0, edx = 0;
    cpu::ops::synth_cpuid(0x80000000u, 0, is64, eax, ebx, ecx, edx);
    if (leaf > eax) return 0;
    cpu::ops::synth_cpuid(leaf, 0, is64, eax, ebx, ecx, edx);
    const u32 regs[4] = {eax, ebx, ecx, edx};
    return low_bit / 32 < 4 ? regs[low_bit / 32] : 0;
}

Prop text_prop(std::u16string_view name, std::u16string text) {
    Prop p;
    p.name = name;
    p.vt = VT_BSTR;
    p.text = std::move(text);
    return p;
}

Prop number_prop(std::u16string_view name, u16 vt, u32 value) {
    Prop p;
    p.name = name;
    p.vt = vt;
    p.number = value;
    return p;
}

std::optional<Prop> system_info_value(const DxDiagPropSpec& spec, const DxDiagHostFacts& f,
                                      bool is64) {
    const std::u16string_view n = spec.name;
    const u64 used_page = f.total_page_file_bytes >= f.avail_page_file_bytes
                              ? f.total_page_file_bytes - f.avail_page_file_bytes
                              : 0;
    const auto text = [&](std::u16string value) { return text_prop(n, std::move(value)); };
    if (n == u"ullPhysicalMemory") return text(widen(std::to_string(f.installed_memory_bytes)));
    if (n == u"ullPhysicalMemoryOS") return text(widen(std::to_string(f.total_phys_bytes)));
    if (n == u"ullUsedPageFile") return text(widen(std::to_string(used_page)));
    if (n == u"ullAvailPageFile") return text(widen(std::to_string(f.avail_page_file_bytes)));
    if (n == u"szWindowsDir") return text(widen(f.windows_directory));
    if (n == u"szBuildLab") {
        if (f.build_lab.empty()) {
            unimplemented_once("DxDiag_SystemInfo szBuildLab: no BuildLab registry value");
        }
        return text(widen(f.build_lab));
    }
    if (n == u"szDxDiagVersion") {
        // dxdiagn's file version with the unmanifested 6.2 major/minor.
        return text(format("%lld.%02lld.%04u.%04u",
                           static_cast<long long>(schema_number(kDxDiagSystemInfoProps, u"dwOSMajorVersion")),
                           static_cast<long long>(schema_number(kDxDiagSystemInfoProps, u"dwOSMinorVersion")),
                           f.system_file_build, f.system_file_revision));
    }
    if (n == u"szOSBuildVersion") {
        // ntoskrnl.exe's file version; a WoW64 caller cannot open it ("N/A").
        if (!is64) return text(format("N/A (%s.%u)", f.current_build.c_str(), f.ubr));
        return text(format("10.0.%u.%u (%s.%u)", f.system_file_build, f.system_file_revision,
                           f.current_build.c_str(), f.ubr));
    }
    if (n == u"szProcessorEnglish") {
        return text(format("%s (%u CPUs), ~%.1fGHz", f.processor_name.c_str(),
                           f.logical_processors, f.processor_mhz / 1000.0));
    }
    if (n == u"szSystemManufacturerEnglish") return text(widen(f.system_manufacturer));
    if (n == u"szSystemModelEnglish") return text(widen(f.system_product_name));
    if (n == u"szBIOSEnglish") return text(widen(f.bios_version));
    if (n == u"szPhysicalMemoryEnglish") {
        return text(format("%lluMB RAM", static_cast<unsigned long long>(f.installed_memory_bytes / kMiB)));
    }
    if (n == u"szPhysicalMemoryEnglishOS") {
        return text(format("%lluMB RAM", static_cast<unsigned long long>(f.total_phys_bytes / kMiB)));
    }
    if (n == u"szCSDVersion") return text(widen(f.csd_version));
    if (n == u"szSystemDPI") {
        return text(format("%u DPI (%u percent)", f.system_dpi, f.system_dpi * 100u / 96u));
    }
    if (n == u"szMachineNameLocalized" || n == u"szMachineNameEnglish") {
        return text(widen(f.computer_name));
    }
    const std::u16string os = os_name(f);
    // "<OS> 64-bit (6.2, Build 9200)": the OS-version numbers are dxdiagn's
    // own unmanifested view (the dwOS* constants above).
    const std::u16string os_ex =
        os + format(" 64-bit (%lld.%lld, Build %lld)",
                    static_cast<long long>(schema_number(kDxDiagSystemInfoProps, u"dwOSMajorVersion")),
                    static_cast<long long>(schema_number(kDxDiagSystemInfoProps, u"dwOSMinorVersion")),
                    static_cast<long long>(schema_number(kDxDiagSystemInfoProps, u"dwOSBuildNumber")));
    if (n == u"szOSLocalized" || n == u"szOSEnglish") return text(os);
    if (n == u"szOSExLocalized" || n == u"szOSExEnglish") return text(os_ex);
    if (n == u"szOSExLongLocalized" || n == u"szOSExLongEnglish") {
        if (f.build_lab.empty()) {
            unimplemented_once("DxDiag_SystemInfo szOSExLong*: no BuildLab registry value");
        }
        return text(os_ex + u" (" + widen(f.build_lab) + u")");
    }
    if (n == u"szLanguagesLocalized" || n == u"szLanguagesEnglish") {
        return text(language_name(f.ui_language) + u" (Regional Setting: " +
                    language_name(f.user_locale) + u")");
    }
    if (n == u"szPageFileLocalized" || n == u"szPageFileEnglish") {
        return text(format("%lluMB used, %lluMB available",
                           static_cast<unsigned long long>(used_page / kMiB),
                           static_cast<unsigned long long>(f.avail_page_file_bytes / kMiB)));
    }
    if (n == u"szTimeLocalized") {
        if ((f.user_locale & 0xFFFFu) != 0x0409u) {
            unimplemented_once("DxDiag_SystemInfo szTimeLocalized: date format of LCID " +
                               std::to_string(f.user_locale));
        }
        return text(local_time(true));
    }
    if (n == u"szTimeEnglish") return text(local_time(false));
    if (n.substr(0, 28) == u"ExtendedCPUFunctionBitmasks_") {
        return number_prop(n, VT_UI4, extended_cpu_bits(n, is64));
    }
    return std::nullopt;
}

std::optional<Prop> display_device_value(const DxDiagPropSpec& spec,
                                         const DxDiagAdapterFacts& a, u32 index, bool is64) {
    const std::u16string_view n = spec.name;
    const auto text = [&](std::u16string value) { return text_prop(n, std::move(value)); };
    // dxdiagn reports "Unknown" for a field it cannot determine; Vitreo's
    // virtual adapter has no driver package, INF node or DXCore record.
    const auto unknown = [&] { return text(u"Unknown"); };
    if (n == u"szDescription" || n == u"szChipType") return text(widen(a.description));
    if (n == u"szKeyDeviceID") {
        // "Enum\" + the device's hardware ID (setupapi SPDRP_HARDWAREID).
        return text(u"Enum\\" + widen(display_device_identity::resolved_hardware_id()));
    }
    // The driver package's class-key values (oracle: szManufacturer =
    // ProviderName, szDACType = HardwareInformation.DacType).
    if (n == u"szManufacturer" && !a.provider_name.empty()) return text(widen(a.provider_name));
    if (n == u"szDACType" && !a.dac_type.empty()) return text(widen(a.dac_type));
    if ((n == u"szDriverDateEnglish" || n == u"szDriverDateLocalized") && a.driver_date != 0) {
        // DriverDateData in local time (oracle, 11-20-2020 at UTC-7):
        // English "11/19/2020 5:00:00 PM", Localized "11/19/2020 17:00:00" --
        // the user locale's short date (M/d/yyyy, as Vitreo's GetDateFormat
        // DATE_SHORTDATE answers) and a 24-hour time.
        const i64 local = static_cast<i64>(a.driver_date / 10'000'000ull) - 11644473600ll +
                          static_cast<i64>(a.driver_date_utc_offset_minutes) * 60;
        const time_t t = static_cast<time_t>(local);
        struct tm c {};
        gmtime_r(&t, &c);
        if (n == u"szDriverDateLocalized") {
            return text(format("%d/%d/%d %02d:%02d:%02d", c.tm_mon + 1, c.tm_mday, c.tm_year + 1900,
                               c.tm_hour, c.tm_min, c.tm_sec));
        }
        const int hour12 = c.tm_hour % 12 == 0 ? 12 : c.tm_hour % 12;
        return text(format("%d/%d/%d %d:%02d:%02d %s", c.tm_mon + 1, c.tm_mday, c.tm_year + 1900,
                           hour12, c.tm_min, c.tm_sec, c.tm_hour < 12 ? "AM" : "PM"));
    }
    if (n == u"szManufacturer" || n == u"szDACType" || n == u"szDriverName" ||
        n == u"szDXCoreAttributes" || n == u"szDriverDateEnglish" ||
        n == u"szDriverDateLocalized" || n == u"szDriverModelEnglish" ||
        n == u"szDriverModelLocalized" || n == u"szDriverNodeStrongName" ||
        n == u"szRankOfInstalledDriver") {
        return unknown();
    }
    if (n == u"lDriverSize") return number_prop(n, VT_I4, 0);
    if (n == u"szDisplayMemoryLocalized" || n == u"szDisplayMemoryEnglish") {
        // DedicatedVideo + DedicatedSystem + SharedSystem memory; a 32-bit
        // caller's SIZE_T fields saturate at 4 GB - 1 (measured: 4095 MB on
        // x86 where x64 reports 12284 MB).
        const auto clamp = [&](u64 v) { return is64 ? v : std::min<u64>(v, 0xFFFFFFFFull); };
        const u64 total = clamp(clamp(a.dedicated_video_memory) +
                                clamp(a.dedicated_system_memory) +
                                clamp(a.shared_system_memory));
        return text(format("%llu MB", static_cast<unsigned long long>(total / kMiB)));
    }
    const u32 v0 = static_cast<u32>(a.driver_version >> 48) & 0xFFFFu;
    const u32 v1 = static_cast<u32>(a.driver_version >> 32) & 0xFFFFu;
    const u32 v2 = static_cast<u32>(a.driver_version >> 16) & 0xFFFFu;
    const u32 v3 = static_cast<u32>(a.driver_version) & 0xFFFFu;
    if (n == u"szDriverAssemblyVersion") return text(format("%u.%u.%u.%u", v0, v1, v2, v3));
    if (n == u"szDriverVersion") return text(format("%u.%02u.%04u.%04u", v0, v1, v2, v3));
    if (n == u"iAdapter") return number_prop(n, VT_UI4, index);
    if (n == u"szVendorId") return text(format("0x%04X", a.vendor_id));
    if (n == u"szDeviceId") return text(format("0x%04X", a.device_id));
    if (n == u"szSubSysId") return text(format("0x%08X", a.subsystem_id));
    if (n == u"szRevisionId") return text(format("0x%04X", a.revision));
    if (n == u"bDX12UEnabled") return number_prop(n, VT_BOOL, a.dx12_ultimate ? 1u : 0u);
    if (n == u"szDX12UStatusLocalized" || n == u"szDX12UStatusEnglish") {
        return text(a.dx12_ultimate ? u"Enabled" : u"Disabled");
    }
    return std::nullopt;
}

template <typename Resolver>
std::vector<Prop> build_props(std::span<const DxDiagPropSpec> specs, const char* container,
                              Resolver&& resolve) {
    std::vector<Prop> props;
    props.reserve(specs.size());
    for (const auto& spec : specs) {
        if (spec.source == DxDiagSource::Constant) {
            if (spec.vt == VT_BSTR) {
                props.push_back(text_prop(spec.name, std::u16string(spec.text)));
            } else {
                props.push_back(number_prop(spec.name, spec.vt, static_cast<u32>(spec.number)));
            }
            continue;
        }
        if (auto value = resolve(spec)) {
            props.push_back(std::move(*value));
            continue;
        }
        Prop missing;
        missing.name = spec.name;
        missing.vt = spec.vt;
        missing.unimplemented = std::string(container) + " " + narrow(spec.name);
        props.push_back(std::move(missing));
    }
    return props;
}

std::shared_ptr<Node> named(std::u16string_view name) {
    auto node = std::make_shared<Node>();
    node->name = name;
    return node;
}

std::shared_ptr<Node> unmodeled(std::u16string_view name, const char* what) {
    auto node = named(name);
    node->unmodeled = std::string("IDxDiagContainer ") + narrow(name) + ": " + what;
    return node;
}

std::shared_ptr<Node> build_tree(const DxDiagHostFacts& f, bool is64) {
    auto root = named(u"");
    for (const auto child : kDxDiagRootChildren) {
        std::shared_ptr<Node> node;
        if (child == u"DxDiag_SystemInfo") {
            node = named(child);
            node->props = build_props(kDxDiagSystemInfoProps, "DxDiag_SystemInfo",
                                      [&](const DxDiagPropSpec& s) {
                                          return system_info_value(s, f, is64);
                                      });
        } else if (child == u"DxDiag_DisplayDevices") {
            node = named(child);
            for (u32 i = 0; i < f.adapters.size(); ++i) {
                auto device = named(widen(std::to_string(i)));
                device->props = build_props(
                    kDxDiagDisplayDeviceProps, "DxDiag_DisplayDevices",
                    [&](const DxDiagPropSpec& s) {
                        return display_device_value(s, f.adapters[i], i, is64);
                    });
                // Empty on every measured machine (VM and RTX 4080).
                for (const auto sub : kDxDiagDisplayDeviceChildren) {
                    device->children.push_back(named(sub));
                }
                node->children.push_back(std::move(device));
            }
        } else if (child == u"DxDiag_DirectSound") {
            node = named(child);
            for (const auto sub : kDxDiagDirectSoundChildren) {
                node->children.push_back(unmodeled(sub, "sound device enumeration"));
            }
        } else if (child == u"DxDiag_DirectMusic") {
            node = named(child);
            node->props = build_props(kDxDiagDirectMusicProps, "DxDiag_DirectMusic",
                                      [](const DxDiagPropSpec&) { return std::optional<Prop>{}; });
            for (auto& p : node->props) {
                if (!p.unimplemented.empty()) p.unimplemented += " (Vitreo has no DirectMusic)";
            }
            for (const auto sub : kDxDiagDirectMusicChildren) {
                node->children.push_back(unmodeled(sub, "DirectMusic port enumeration"));
            }
        } else if (child == u"DxDiag_DirectInput") {
            node = named(child);
            node->props = build_props(kDxDiagDirectInputProps, "DxDiag_DirectInput",
                                      [](const DxDiagPropSpec&) { return std::optional<Prop>{}; });
            for (const auto sub : kDxDiagDirectInputChildren) {
                node->children.push_back(unmodeled(sub, "DirectInput device tree"));
            }
        } else if (child == u"DxDiag_DirectPlay") {
            node = named(child);
            node->props = build_props(kDxDiagDirectPlayProps, "DxDiag_DirectPlay",
                                      [](const DxDiagPropSpec&) { return std::optional<Prop>{}; });
            for (const auto sub : kDxDiagDirectPlayChildren) {
                node->children.push_back(unmodeled(sub, "DirectPlay enumeration"));
            }
        } else if (child == u"DxDiag_DirectXFiles") {
            node = unmodeled(child, "DirectX file list");
            node->props = build_props(kDxDiagDirectXFilesProps, "DxDiag_DirectXFiles",
                                      [](const DxDiagPropSpec&) { return std::optional<Prop>{}; });
        } else {
            // DxDiag_SystemDevices, DxDiag_DirectShowFilters, DxDiag_LogicalDisks.
            node = unmodeled(child, "enumeration");
        }
        root->children.push_back(std::move(node));
    }
    return root;
}

// --- objects ---------------------------------------------------------------

struct ProviderObject {
    u32 refs = 1;
    bool initialized = false;
    std::shared_ptr<Node> root;
};

struct ContainerObject {
    u32 refs = 1;
    std::shared_ptr<Node> node;
    std::shared_ptr<Node> keep_root;  // the tree outlives the provider
};

struct DxDiagState {
    std::mutex mutex;
    GuestAddr vtables[2][2] = {};  // [interface][is64]
    std::unordered_map<GuestAddr, ProviderObject> providers;
    std::unordered_map<GuestAddr, ContainerObject> containers;
};

DxDiagState& state_of(ComCoreManager& mgr) {
    static std::mutex slot_mutex;
    std::lock_guard lock(slot_mutex);
    auto& slot = mgr.dxdiag_state_slot();
    if (!slot) slot = std::make_shared<DxDiagState>();
    return *std::static_pointer_cast<DxDiagState>(slot);
}

GuestAddr vtable_for(ComCoreManager& mgr, Marshaler& m, DxDiagState& st,
                     DxDiagInterface iface) {
    const usize i = static_cast<usize>(iface);
    const usize b = m.cpu_is_64bit() ? 1 : 0;
    std::lock_guard lock(st.mutex);
    if (st.vtables[i][b] != 0) return st.vtables[i][b];
    std::vector<std::string_view> names;
    for (const auto& row : kMethods) {
        if (row.iface == iface) names.push_back(row.export_name);
    }
    const GuestAddr holder = mgr.allocate_builtin_object(m, names);
    if (holder == 0) return 0;
    const GuestAddr vtable = static_cast<GuestAddr>(m.read_ptr(holder).value_or(0));
    st.vtables[i][b] = vtable;
    return vtable;
}

GuestAddr new_object(ComCoreManager& mgr, Marshaler& m, DxDiagState& st,
                     DxDiagInterface iface) {
    const GuestAddr vtable = vtable_for(mgr, m, st, iface);
    if (vtable == 0) return 0;
    const GuestAddr object = mgr.co_task_mem_alloc_guest(m.cpu_is_64bit() ? 8u : 4u);
    if (object == 0) return 0;
    if (m.write_ptr(object, vtable).is_err()) {
        mgr.co_task_mem_free_guest(object);
        return 0;
    }
    return object;
}

constexpr guest_text::U16zLimits kNameText{4096, guest_text::OnFault::Fail, guest_text::OnCap::Truncate};

/// Enum*Names: the measured buffer contract.
u32 copy_name(Marshaler& m, std::u16string_view name, GuestAddr buffer, u32 cch) {
    const usize count = std::min<usize>(name.size(), cch - 1);
    for (usize i = 0; i < count; ++i) {
        if (m.write_u16(buffer + i * 2, static_cast<u16>(name[i])).is_err()) return kE_POINTER;
    }
    (void)m.write_u16(buffer + count * 2, 0);
    return name.size() + 1 > cch ? kInsufficientBuffer : kS_OK;
}

u32 query_interface(Marshaler& m, DxDiagState& st, const Guid& own_iid) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr ppv = m.arg_ptr(2);
    if (ppv == 0) return kE_POINTER;
    std::optional<Guid> iid;
    if (riid != 0) {
        if (auto read = m.read_struct<Guid>(riid); read.is_ok()) iid = read.value();
    }
    if (!iid) {
        (void)m.write_ptr(ppv, 0);
        return kE_INVALIDARG;
    }
    if (!guid_equal(*iid, IID_IUNKNOWN) && !guid_equal(*iid, own_iid)) {
        (void)m.write_ptr(ppv, 0);
        return kE_NOINTERFACE;
    }
    {
        std::lock_guard lock(st.mutex);
        if (auto p = st.providers.find(self); p != st.providers.end()) ++p->second.refs;
        else if (auto c = st.containers.find(self); c != st.containers.end()) ++c->second.refs;
        else return kE_UNEXPECTED;
    }
    (void)m.write_ptr(ppv, self);
    return kS_OK;
}

u32 add_ref(Marshaler& m, DxDiagState& st) {
    const GuestAddr self = m.arg_ptr(0);
    std::lock_guard lock(st.mutex);
    if (auto p = st.providers.find(self); p != st.providers.end()) return ++p->second.refs;
    if (auto c = st.containers.find(self); c != st.containers.end()) return ++c->second.refs;
    return 0;
}

u32 release(ComCoreManager& mgr, Marshaler& m, DxDiagState& st) {
    const GuestAddr self = m.arg_ptr(0);
    u32 refs = 0;
    bool free_it = false;
    {
        std::lock_guard lock(st.mutex);
        if (auto p = st.providers.find(self); p != st.providers.end()) {
            refs = p->second.refs > 0 ? --p->second.refs : 0;
            if (refs == 0) {
                st.providers.erase(p);
                free_it = true;
            }
        } else if (auto c = st.containers.find(self); c != st.containers.end()) {
            refs = c->second.refs > 0 ? --c->second.refs : 0;
            if (refs == 0) {
                st.containers.erase(c);
                free_it = true;
            }
        }
    }
    if (free_it) mgr.co_task_mem_free_guest(self);
    return refs;
}

u32 make_container(ComCoreManager& mgr, Marshaler& m, DxDiagState& st,
                   std::shared_ptr<Node> node, std::shared_ptr<Node> root, GuestAddr out) {
    const GuestAddr object = new_object(mgr, m, st, DxDiagInterface::IDxDiagContainer);
    if (object == 0) return kE_OUTOFMEMORY;
    {
        std::lock_guard lock(st.mutex);
        st.containers[object] = ContainerObject{1, std::move(node), std::move(root)};
    }
    if (m.write_ptr(out, object).is_err()) {
        std::lock_guard lock(st.mutex);
        st.containers.erase(object);
        mgr.co_task_mem_free_guest(object);
        (void)m.raise_access_violation(true, out);
        return kE_POINTER;
    }
    return kS_OK;
}

u32 provider_initialize(ComCoreManager& mgr, Marshaler& m, DxDiagState& st) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr params = m.arg_ptr(1);
    if (params == 0) return kE_POINTER;
    const bool is64 = m.cpu_is_64bit();
    const u32 size = m.read_u32(params).value_or(0);
    const u32 version = m.read_u32(params + 4).value_or(0);
    // sizeof(DXDIAG_INIT_PARAMS): DWORD, DWORD, BOOL, VOID* (dxdiag.h).
    if (size != (is64 ? 24u : 16u) || version != kDxDiagDx9SdkVersion) return kE_INVALIDARG;
    DxDiagHostFacts facts;
    const auto& provider = mgr.dxdiag_facts_provider();
    if (!provider || !provider(m, facts)) {
        unimplemented_once("IDxDiagProvider::Initialize: no machine facts source installed");
        return kE_NOTIMPL;
    }
    auto root = build_tree(facts, is64);
    std::lock_guard lock(st.mutex);
    auto found = st.providers.find(self);
    if (found == st.providers.end()) return kE_UNEXPECTED;
    found->second.root = std::move(root);
    found->second.initialized = true;
    return kS_OK;
}

u32 provider_get_root(ComCoreManager& mgr, Marshaler& m, DxDiagState& st) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    std::shared_ptr<Node> root;
    {
        std::lock_guard lock(st.mutex);
        auto found = st.providers.find(self);
        if (found == st.providers.end()) return kE_UNEXPECTED;
        if (!found->second.initialized) return kCO_E_NOTINITIALIZED;
        root = found->second.root;
    }
    if (out == 0) {
        // Not checked on Windows: the write faults.
        (void)m.raise_access_violation(true, 0);
        return kE_POINTER;
    }
    return make_container(mgr, m, st, root, root, out);
}

std::pair<std::shared_ptr<Node>, std::shared_ptr<Node>> container_node(Marshaler& m,
                                                                       DxDiagState& st) {
    std::lock_guard lock(st.mutex);
    auto found = st.containers.find(m.arg_ptr(0));
    if (found == st.containers.end()) return {};
    return {found->second.node, found->second.keep_root};
}

void note_unmodeled(const Node& node) {
    if (!node.unmodeled.empty()) unimplemented_once(node.unmodeled);
}

u32 container_method(ComCoreManager& mgr, Marshaler& m, DxDiagState& st, u32 slot) {
    auto [node, root] = container_node(m, st);
    if (!node) return kE_UNEXPECTED;
    switch (slot) {
    case 3: {  // GetNumberOfChildContainers(DWORD*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kE_INVALIDARG;
        note_unmodeled(*node);
        return m.write_u32(out, static_cast<u32>(node->children.size())).is_ok() ? kS_OK
                                                                                 : kE_POINTER;
    }
    case 4: {  // EnumChildContainerNames(DWORD, LPWSTR, DWORD)
        const u32 index = static_cast<u32>(m.arg(1));
        const GuestAddr buffer = m.arg_ptr(2);
        const u32 cch = static_cast<u32>(m.arg(3));
        note_unmodeled(*node);
        if (buffer == 0 || cch == 0 || index >= node->children.size()) return kE_INVALIDARG;
        return copy_name(m, node->children[index]->name, buffer, cch);
    }
    case 5: {  // GetChildContainer(LPCWSTR, IDxDiagContainer**)
        const GuestAddr name_ptr = m.arg_ptr(1);
        const GuestAddr out = m.arg_ptr(2);
        if (name_ptr == 0 || out == 0) return kE_INVALIDARG;
        const auto name = guest_text::read_u16z(m.memory(), name_ptr, kNameText);
        (void)m.write_ptr(out, 0);
        if (!name || name->empty()) return kE_INVALIDARG;
        std::shared_ptr<Node> at = node;
        usize start = 0;
        while (start < name->size()) {
            const usize dot = name->find(u'.', start);
            const usize end = dot == std::u16string::npos ? name->size() : dot;
            const std::u16string_view part(name->data() + start, end - start);
            if (part.empty()) return kE_INVALIDARG;
            note_unmodeled(*at);
            const auto next = std::find_if(at->children.begin(), at->children.end(),
                                           [&](const auto& c) { return c->name == part; });
            if (next == at->children.end()) return kE_INVALIDARG;
            at = *next;
            if (dot == std::u16string::npos) break;
            start = dot + 1;  // a trailing '.' ends the walk here
        }
        return make_container(mgr, m, st, at, root, out);
    }
    case 6: {  // GetNumberOfProps(DWORD*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kE_INVALIDARG;
        return m.write_u32(out, static_cast<u32>(node->props.size())).is_ok() ? kS_OK
                                                                              : kE_POINTER;
    }
    case 7: {  // EnumPropNames(DWORD, LPWSTR, DWORD)
        const u32 index = static_cast<u32>(m.arg(1));
        const GuestAddr buffer = m.arg_ptr(2);
        const u32 cch = static_cast<u32>(m.arg(3));
        if (buffer == 0 || cch == 0 || index >= node->props.size()) return kE_INVALIDARG;
        return copy_name(m, node->props[index].name, buffer, cch);
    }
    case 8: {  // GetProp(LPCWSTR, VARIANT*)
        const GuestAddr name_ptr = m.arg_ptr(1);
        const GuestAddr variant = m.arg_ptr(2);
        if (name_ptr == 0 || variant == 0) return kE_INVALIDARG;
        const auto name = guest_text::read_u16z(m.memory(), name_ptr, kNameText);
        if (!name) return kE_INVALIDARG;
        const auto prop = std::find_if(node->props.begin(), node->props.end(),
                                       [&](const Prop& p) { return p.name == *name; });
        if (prop == node->props.end()) return kE_INVALIDARG;
        if (!prop->unimplemented.empty()) {
            unimplemented_once("IDxDiagContainer::GetProp " + prop->unimplemented);
            return kE_NOTIMPL;
        }
        GuestAddr bstr = 0;
        if (prop->vt == VT_BSTR) {
            bstr = mgr.allocate_bstr(m, prop->text);
            if (bstr == 0) return kE_OUTOFMEMORY;
        }
        // The caller's VARIANT is replaced (VariantClear semantics).
        if (mgr.guest_call()) (void)mgr.call_oleaut32(m, "VariantClear", {variant});
        const u8 zeros[16] = {};
        (void)m.memory().write_bytes(variant, reinterpret_cast<const Byte*>(zeros),
                                     sizeof(zeros));
        (void)m.write_u16(variant, prop->vt);
        if (prop->vt == VT_BSTR) {
            (void)m.write_ptr(variant + 8, bstr);
        } else if (prop->vt == VT_BOOL) {
            (void)m.write_u16(variant + 8, prop->number != 0 ? 0xFFFFu : 0u);
        } else {
            (void)m.write_u32(variant + 8, prop->number);
        }
        return kS_OK;
    }
    default:
        return kE_NOTIMPL;
    }
}

} // namespace

bool dxdiag_is_provider_clsid(const Guid& clsid) {
    return guid_equal(clsid, kClsidDxDiagProvider);
}

u32 dxdiag_co_create_instance(ComCoreManager& mgr, Marshaler& m, const Guid& clsid,
                              const Guid& iid, GuestAddr outer, GuestAddr ppv,
                              bool& claimed) {
    claimed = dxdiag_is_provider_clsid(clsid);
    if (!claimed) return kE_UNEXPECTED;
    if (outer != 0) return kCLASS_E_NOAGGREGATION;
    if (!guid_equal(iid, IID_IUNKNOWN) && !guid_equal(iid, kIidDxDiagProvider)) {
        return kE_NOINTERFACE;
    }
    DxDiagState& st = state_of(mgr);
    const GuestAddr object = new_object(mgr, m, st, DxDiagInterface::IDxDiagProvider);
    if (object == 0) return kE_OUTOFMEMORY;
    {
        std::lock_guard lock(st.mutex);
        st.providers[object] = ProviderObject{};
    }
    if (m.write_ptr(ppv, object).is_err()) {
        std::lock_guard lock(st.mutex);
        st.providers.erase(object);
        mgr.co_task_mem_free_guest(object);
        return kE_INVALIDARG;
    }
    return kS_OK;
}

u32 dxdiag_method(ComCoreManager& mgr, Marshaler& m, DxDiagInterface iface, u32 slot) {
    DxDiagState& st = state_of(mgr);
    const Guid& own_iid = iface == DxDiagInterface::IDxDiagProvider ? kIidDxDiagProvider
                                                                    : kIidDxDiagContainer;
    switch (slot) {
    case 0: return query_interface(m, st, own_iid);
    case 1: return add_ref(m, st);
    case 2: return release(mgr, m, st);
    default: break;
    }
    if (iface == DxDiagInterface::IDxDiagProvider) {
        if (slot == 3) return provider_initialize(mgr, m, st);
        if (slot == 4) return provider_get_root(mgr, m, st);
        return kE_NOTIMPL;
    }
    return container_method(mgr, m, st, slot);
}

void append_dxdiag_thunks(DllExports& exports, ComCoreManager& mgr) {
    for (const auto& row : kMethods) {
        exports.entries.push_back(ExportEntry{
            std::string(row.export_name), 0,
            [&mgr, iface = row.iface, slot = row.slot](Marshaler& m) {
                m.set_return(dxdiag_method(mgr, m, iface, slot));
            },
            static_cast<u16>(row.stdcall_bytes)});
    }
}

} // namespace vitreo::winapi::ole32
