// SPDX-License-Identifier: LGPL-2.1-only
/// @file wmi_instances.cpp
/// @brief WMI instances from Vitreo's machine facts (see wmi_instances.hpp).
///
/// SMBIOS field offsets are DSP0134 3.6.0; which field feeds which property,
/// and how Windows transforms it, is from each class's Learn page and was
/// checked against two Windows 11 machines (a QEMU VM and an ASUS Z790 PC):
///   * Win32_BIOS: Name, Caption, Description, SoftwareElementID and
///     SMBIOSBIOSVersion are the Type 0 BIOS Version string; Version and
///     BIOSVersion are HARDWARE\DESCRIPTION\System SystemBiosVersion (first
///     element, and all of it); BiosCharacteristics lists the set bits of the
///     Type 0 characteristics qword (0-31), of extension byte 1 (32 + bit) and
///     of extension byte 2 (40 + bit); ReleaseDate is mm/dd/yyyy as
///     yyyymmdd000000.000000+000; SerialNumber is the Type 1 serial.
///   * Win32_ComputerSystemProduct: Type 1 manufacturer, product, version,
///     serial and UUID (first three fields little-endian); SKUNumber NULL.
///   * Win32_BaseBoard: Type 2 strings, feature flags bit 0 HostingBoard,
///     1 RequiresDaughterBoard, 2 Removable, 3 Replaceable, 4 HotSwappable.
///   * Win32_Processor: Name, Manufacturer, Caption/Description and the clock
///     speeds are the CentralProcessor\0 registry values, not SMBIOS; Version is
///     "". SocketDesignation, Family (Family 2 when Family is FEh), ProcessorId
///     (ID qword as EDX:EAX hex), CpuStatus (status bits 0-2), UpgradeMethod,
///     ExtClock (0 is NULL), voltage (bit 7: CurrentVoltage, else VoltageCaps),
///     core/enabled/thread counts and Characteristics are Type 4; L2/L3 sizes
///     are the Type 7 caches it references, in KB; serial, asset tag and part
///     number strings are "" when absent.
///   * Win32_PhysicalMemory: Type 17, FormFactor and MemoryType translated to
///     their CIM codes; Tag "Physical Memory <index of the Type 17 structure>".
///   * Win32_ComputerSystem: Type 1 / 3 fields; the Type 24 and 23 fields read
///     3 / -1 when those structures are absent (both machines).

#include "winapi/com/ole32/wmi_instances.hpp"
#include "vitreo/filetime.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <span>

namespace vitreo::winapi::inline ole32 {

namespace {

using namespace wmi;

// --- SMBIOS ----------------------------------------------------------------------

struct Structure {
    u8 type = 0;
    std::span<const u8> formatted;
    std::vector<std::string> strings;
    u16 handle = 0;
    usize ordinal = 0;  ///< index among structures of its type

    [[nodiscard]] u8 byte(usize off) const { return off < formatted.size() ? formatted[off] : 0; }
    [[nodiscard]] u16 word(usize off) const {
        return off + 1 < formatted.size() ? static_cast<u16>(formatted[off] | (formatted[off + 1] << 8)) : 0;
    }
    [[nodiscard]] u32 dword(usize off) const {
        return off + 3 < formatted.size() ? static_cast<u32>(word(off) | (u32{word(off + 2)} << 16)) : 0;
    }
    [[nodiscard]] u64 qword(usize off) const {
        return off + 7 < formatted.size() ? (dword(off) | (u64{dword(off + 4)} << 32)) : 0;
    }
    [[nodiscard]] bool has(usize off) const { return off < formatted.size(); }
    /// String field at @p off; nullopt when the field is absent, "" for index 0.
    [[nodiscard]] std::optional<std::u16string> str(usize off) const {
        if (!has(off)) return std::nullopt;
        const u8 i = byte(off);
        if (i == 0 || i > strings.size()) return std::u16string();
        return widen(strings[i - 1]);
    }
};

std::vector<Structure> parse_smbios(std::span<const u8> table) {
    std::vector<Structure> out;
    std::array<usize, 256> counts{};
    usize p = 0;
    while (p + 4 <= table.size()) {
        const u8 type = table[p];
        const u8 len = table[p + 1];
        if (len < 4 || p + len > table.size()) break;
        Structure s;
        s.type = type;
        s.formatted = table.subspan(p, len);
        s.handle = static_cast<u16>(table[p + 2] | (table[p + 3] << 8));
        s.ordinal = counts[type]++;
        usize q = p + len;
        if (q + 1 < table.size() && table[q] == 0 && table[q + 1] == 0) {
            q += 2;
        } else {
            while (q < table.size() && table[q] != 0) {
                usize e = q;
                while (e < table.size() && table[e] != 0) ++e;
                s.strings.emplace_back(reinterpret_cast<const char*>(table.data() + q), e - q);
                q = e + 1;
            }
            ++q;
        }
        out.push_back(std::move(s));
        if (type == 127) break;
        p = q;
    }
    return out;
}

const Structure* first(const std::vector<Structure>& all, u8 type) {
    for (const auto& s : all) if (s.type == type) return &s;
    return nullptr;
}

const Structure* by_handle(const std::vector<Structure>& all, u16 handle) {
    for (const auto& s : all) if (s.handle == handle) return &s;
    return nullptr;
}

// --- helpers ---------------------------------------------------------------------

std::u16string hex(u64 v, int digits) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%0*llX", digits, static_cast<unsigned long long>(v));
    return widen(buf);
}

std::u16string dec(u64 v) { return widen(std::to_string(v)); }

struct Setter {
    WmiInstance& inst;
    void s(std::u16string_view name, std::u16string v) { (void)set_value(inst, name, CimValue::string(std::move(v))); }
    void so(std::u16string_view name, const std::optional<std::u16string>& v) { if (v) s(name, *v); }
    void i(std::u16string_view name, i64 v) { (void)set_value(inst, name, CimValue::integer(v)); }
    void u(std::u16string_view name, u64 v) { (void)set_value(inst, name, CimValue::unsigned_integer(v)); }
    void b(std::u16string_view name, bool v) { (void)set_value(inst, name, CimValue::boolean(v)); }
    void sa(std::u16string_view name, std::vector<std::u16string> v) { (void)set_value(inst, name, CimValue::strings(std::move(v))); }
    void ia(std::u16string_view name, std::vector<i64> v) { (void)set_value(inst, name, CimValue::integers(std::move(v))); }
};

std::u16string smbios_uuid(const Structure& t1) {
    // DSP0134 7.2.1: time_low, time_mid, time_hi_and_version little-endian.
    const u8* u = t1.formatted.data() + 8;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6], u[8], u[9], u[10], u[11], u[12],
                  u[13], u[14], u[15]);
    return widen(buf);
}

/// mm/dd/yyyy (DSP0134 7.1 BIOS Release Date) as a CIM_DATETIME.
std::optional<std::u16string> smbios_date(const std::u16string& text) {
    const std::string s = narrow(text);
    unsigned mm = 0, dd = 0, yy = 0;
    if (std::sscanf(s.c_str(), "%u/%u/%u", &mm, &dd, &yy) != 3) return std::nullopt;
    if (yy < 100) yy += 1900;  // the two-digit year of SMBIOS < 2.3
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u000000.000000+000", yy, mm, dd);
    return widen(buf);
}

/// SMBIOS Memory Device Form Factor (DSP0134 7.18.1) -> Win32_PhysicalMemory FormFactor.
i64 cim_form_factor(u8 smbios) {
    switch (smbios) {
    case 0x01: return 1;   // Other
    case 0x02: return 0;   // Unknown
    case 0x03: return 7;   // SIMM
    case 0x04: return 2;   // SIP
    case 0x06: return 3;   // DIP
    case 0x07: return 4;   // ZIP
    case 0x08: return 6;   // Proprietary Card
    case 0x09: return 8;   // DIMM
    case 0x0A: return 9;   // TSOP
    case 0x0C: return 11;  // RIMM
    case 0x0D: return 12;  // SODIMM
    case 0x0E: return 13;  // SRIMM
    default: return 0;     // Chip, Row of chips, FB-DIMM, Die: no CIM value
    }
}

/// SMBIOS Memory Device Type (DSP0134 7.18.2) -> Win32_PhysicalMemory MemoryType.
i64 cim_memory_type(u8 smbios) {
    // By name (DSP0134 7.18.2 vs Learn Win32_PhysicalMemory MemoryType):
    // QEMU's RAM (07h) reads 9 on Windows.
    switch (smbios) {
    case 0x01: return 1;   // Other
    case 0x03: return 2;   // DRAM
    case 0x04: return 6;   // EDRAM
    case 0x05: return 7;   // VRAM
    case 0x06: return 8;   // SRAM
    case 0x07: return 9;   // RAM
    case 0x08: return 10;  // ROM
    case 0x09: return 11;  // Flash
    case 0x0A: return 12;  // EEPROM
    case 0x0B: return 13;  // FEPROM
    case 0x0C: return 14;  // EPROM
    case 0x0D: return 15;  // CDRAM
    case 0x0E: return 16;  // 3DRAM
    case 0x0F: return 17;  // SDRAM
    case 0x10: return 18;  // SGRAM
    case 0x11: return 19;  // RDRAM
    case 0x12: return 20;  // DDR
    case 0x13: return 21;  // DDR2
    case 0x14: return 22;  // DDR2 FB-DIMM
    case 0x18: return 24;  // DDR3
    case 0x19: return 25;  // FBD2
    case 0x1A: return 26;  // DDR4
    default: return 0;     // Unknown, and the types CIM has no value for (DDR5, LPDDRx: the Z790 PC's DDR5 reads 0)
    }
}

// --- classes ---------------------------------------------------------------------

void add(std::vector<WmiInstance>& out, std::u16string_view cls_name,
         const std::function<void(Setter&)>& fill) {
    const WmiClassSpec* cls = find_class(u"ROOT\\CIMV2", cls_name);
    if (cls == nullptr) return;
    WmiInstance inst = make_instance(*cls);
    Setter s{inst};
    fill(s);
    out.push_back(std::move(inst));
}

void processor(std::vector<WmiInstance>& out, const WmiHostFacts& f, const std::vector<Structure>& sm) {
    usize index = 0;
    for (const auto& t4 : sm) {
        if (t4.type != 4) continue;
        add(out, u"Win32_Processor", [&](Setter& s) {
            s.i(u"AddressWidth", 64);
            s.i(u"Architecture", 9);  // PROCESSOR_ARCHITECTURE_AMD64
            s.so(u"AssetTag", t4.str(0x21));
            s.i(u"Availability", 3);
            s.s(u"Caption", f.cpu_identifier);
            s.s(u"Description", f.cpu_identifier);
            if (t4.has(0x26)) s.i(u"Characteristics", t4.word(0x26));
            s.i(u"CpuStatus", t4.byte(0x18) & 0x7);
            s.s(u"CreationClassName", u"Win32_Processor");
            if (f.cpu_mhz) {
                s.i(u"CurrentClockSpeed", f.cpu_mhz);
                s.i(u"MaxClockSpeed", f.cpu_mhz);
            }
            const u8 voltage = t4.byte(0x11);
            if (voltage & 0x80) s.i(u"CurrentVoltage", voltage & 0x7F);
            else s.i(u"VoltageCaps", voltage & 0x0F);
            s.i(u"DataWidth", 64);
            s.s(u"DeviceID", u"CPU" + dec(index));
            if (const u16 ext = t4.word(0x12)) s.i(u"ExtClock", ext);
            const u8 family = t4.byte(0x06);
            s.i(u"Family", family == 0xFE && t4.has(0x29) ? t4.word(0x28) : family);
            for (const auto& [off, prop] : {std::pair<usize, std::u16string_view>{0x1C, u"L2CacheSize"},
                                            {0x1E, u"L3CacheSize"}}) {
                const u16 h = t4.word(off);
                if (const Structure* cache = h != 0xFFFF ? by_handle(sm, h) : nullptr) {
                    // DSP0134 7.8: Installed Cache Size 2 (dword) supersedes the word form.
                    u64 kb = cache->word(0x09) & 0x7FFF;
                    if (cache->word(0x09) & 0x8000) kb *= 64;
                    if (cache->word(0x09) == 0xFFFF && cache->has(0x1A)) {
                        const u32 v2 = cache->dword(0x17);
                        kb = (v2 & 0x80000000u) ? u64{v2 & 0x7FFFFFFFu} * 64 : v2;
                    }
                    s.i(prop, static_cast<i64>(kb));
                }
            }
            s.i(u"L3CacheSpeed", 0);
            s.i(u"Level", f.processor_level);
            s.s(u"Manufacturer", f.cpu_vendor);
            s.s(u"Name", f.cpu_name);
            const u8 cores = t4.byte(0x23), enabled = t4.byte(0x24), threads = t4.byte(0x25);
            if (t4.has(0x23)) s.i(u"NumberOfCores", cores == 0xFF && t4.has(0x2B) ? t4.word(0x2A) : cores);
            if (t4.has(0x24)) s.i(u"NumberOfEnabledCore", enabled == 0xFF && t4.has(0x2D) ? t4.word(0x2C) : enabled);
            if (t4.has(0x25)) s.i(u"ThreadCount", threads == 0xFF && t4.has(0x2F) ? t4.word(0x2E) : threads);
            s.i(u"NumberOfLogicalProcessors", f.logical_processors);
            s.so(u"PartNumber", t4.str(0x22));
            s.b(u"PowerManagementSupported", false);
            s.s(u"ProcessorId", hex(t4.dword(0x0C), 8) + hex(t4.dword(0x08), 8));
            s.i(u"ProcessorType", t4.byte(0x05));
            s.s(u"Role", u"CPU");
            s.b(u"SecondLevelAddressTranslationExtensions", false);
            s.so(u"SerialNumber", t4.str(0x20));
            s.so(u"SocketDesignation", t4.str(0x04));
            s.s(u"Status", u"OK");
            s.i(u"StatusInfo", 3);
            s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
            s.s(u"SystemName", f.computer_name);
            s.i(u"UpgradeMethod", t4.byte(0x19));
            s.s(u"Version", u"");
            s.b(u"VirtualizationFirmwareEnabled", false);
            s.b(u"VMMonitorModeExtensions", f.vmx);
        });
        ++index;
    }
}

void bios(std::vector<WmiInstance>& out, const WmiHostFacts& f, const std::vector<Structure>& sm) {
    const Structure* t0 = first(sm, 0);
    if (t0 == nullptr) return;
    const Structure* t1 = first(sm, 1);
    add(out, u"Win32_BIOS", [&](Setter& s) {
        std::vector<i64> chars;
        const u64 q = t0->qword(0x0A);
        for (int i = 0; i < 32; ++i) if (q >> i & 1) chars.push_back(i);
        if (t0->has(0x12)) for (int i = 0; i < 8; ++i) if (t0->byte(0x12) >> i & 1) chars.push_back(32 + i);
        if (t0->has(0x13)) for (int i = 0; i < 8; ++i) if (t0->byte(0x13) >> i & 1) chars.push_back(40 + i);
        s.ia(u"BiosCharacteristics", std::move(chars));
        if (!f.system_bios_version.empty()) {
            s.sa(u"BIOSVersion", f.system_bios_version);
            s.s(u"Version", f.system_bios_version.front());
        }
        const auto version = t0->str(0x05).value_or(u"");
        s.s(u"Caption", version);
        s.s(u"Description", version);
        s.s(u"Name", version);
        s.s(u"SMBIOSBIOSVersion", version);
        s.s(u"SoftwareElementID", version);
        if (t0->has(0x17)) {
            s.i(u"EmbeddedControllerMajorVersion", t0->byte(0x16));
            s.i(u"EmbeddedControllerMinorVersion", t0->byte(0x17));
        }
        if (t0->has(0x15)) {
            s.i(u"SystemBiosMajorVersion", t0->byte(0x14));
            s.i(u"SystemBiosMinorVersion", t0->byte(0x15));
        }
        s.so(u"Manufacturer", t0->str(0x04));
        s.b(u"PrimaryBIOS", true);
        if (auto date = t0->str(0x08); date && !date->empty()) {
            if (auto cim = smbios_date(*date)) s.s(u"ReleaseDate", *cim);
        }
        if (t1) s.so(u"SerialNumber", t1->str(0x07));
        s.i(u"SMBIOSMajorVersion", f.smbios_major);
        s.i(u"SMBIOSMinorVersion", f.smbios_minor);
        s.b(u"SMBIOSPresent", true);
        s.i(u"SoftwareElementState", 3);  // Running
        s.s(u"Status", u"OK");
        s.i(u"TargetOperatingSystem", 0);
    });
}

void baseboard(std::vector<WmiInstance>& out, const std::vector<Structure>& sm) {
    usize n = 0;
    for (const auto& t2 : sm) {
        if (t2.type != 2) continue;
        add(out, u"Win32_BaseBoard", [&](Setter& s) {
            const std::u16string tag = n == 0 ? std::u16string(u"Base Board") : u"Base Board #" + dec(n);
            s.s(u"Caption", u"Base Board");
            s.s(u"Description", u"Base Board");
            s.s(u"Name", u"Base Board");
            s.s(u"Tag", tag);
            s.s(u"CreationClassName", u"Win32_BaseBoard");
            const u8 features = t2.byte(0x09);
            if (t2.has(0x09)) {
                s.b(u"HostingBoard", features & 0x01);
                s.b(u"RequiresDaughterBoard", features & 0x02);
                s.b(u"Removable", features & 0x04);
                s.b(u"Replaceable", features & 0x08);
                s.b(u"HotSwappable", features & 0x10);
            }
            s.so(u"Manufacturer", t2.str(0x04));
            s.so(u"Product", t2.str(0x05));
            s.so(u"Version", t2.str(0x06));
            s.so(u"SerialNumber", t2.str(0x07));
            s.b(u"PoweredOn", true);
            s.s(u"Status", u"OK");
            // ConfigOptions: the Type 12 strings.
            std::vector<std::u16string> options;
            for (const auto& t12 : sm) {
                if (t12.type != 12) continue;
                for (const auto& str : t12.strings) options.push_back(widen(str));
            }
            if (!options.empty()) s.sa(u"ConfigOptions", std::move(options));
        });
        ++n;
    }
}

void product(std::vector<WmiInstance>& out, const std::vector<Structure>& sm) {
    const Structure* t1 = first(sm, 1);
    if (t1 == nullptr) return;
    add(out, u"Win32_ComputerSystemProduct", [&](Setter& s) {
        s.s(u"Caption", u"Computer System Product");
        s.s(u"Description", u"Computer System Product");
        s.so(u"IdentifyingNumber", t1->str(0x07));
        s.so(u"Name", t1->str(0x05));
        if (t1->has(0x17)) s.s(u"UUID", smbios_uuid(*t1));
        s.so(u"Vendor", t1->str(0x04));
        s.so(u"Version", t1->str(0x06));
    });
}

void physical_memory(std::vector<WmiInstance>& out, const std::vector<Structure>& sm) {
    for (const auto& t17 : sm) {
        if (t17.type != 17) continue;
        const u16 size = t17.word(0x0C);
        if (size == 0) continue;  // no device installed in this socket
        add(out, u"Win32_PhysicalMemory", [&](Setter& s) {
            if (t17.has(0x1B)) s.i(u"Attributes", t17.byte(0x1B) & 0x0F);
            s.so(u"BankLabel", t17.str(0x11));
            u64 bytes = 0;
            if (size == 0x7FFF && t17.has(0x1F)) bytes = u64{t17.dword(0x1C) & 0x7FFFFFFFu} << 20;
            else if (size != 0xFFFF) bytes = (size & 0x8000) ? u64{size & 0x7FFFu} << 10 : u64{size} << 20;
            if (bytes) s.u(u"Capacity", bytes);
            s.s(u"Caption", u"Physical Memory");
            s.s(u"Description", u"Physical Memory");
            s.s(u"Name", u"Physical Memory");
            s.s(u"CreationClassName", u"Win32_PhysicalMemory");
            s.s(u"Tag", u"Physical Memory " + dec(t17.ordinal));
            if (t17.has(0x21) && t17.word(0x20)) s.i(u"ConfiguredClockSpeed", t17.word(0x20));
            if (t17.has(0x27)) {
                if (t17.word(0x22)) s.i(u"MinVoltage", t17.word(0x22));
                if (t17.word(0x24)) s.i(u"MaxVoltage", t17.word(0x24));
                if (t17.word(0x26)) s.i(u"ConfiguredVoltage", t17.word(0x26));
            }
            if (t17.word(0x0A) != 0xFFFF) s.i(u"DataWidth", t17.word(0x0A));
            if (t17.word(0x08) != 0xFFFF) s.i(u"TotalWidth", t17.word(0x08));
            s.so(u"DeviceLocator", t17.str(0x10));
            s.i(u"FormFactor", cim_form_factor(t17.byte(0x0E)));
            s.so(u"Manufacturer", t17.str(0x17));
            s.i(u"MemoryType", cim_memory_type(t17.byte(0x12)));
            s.i(u"SMBIOSMemoryType", t17.byte(0x12));
            // An absent string (index 0) is NULL here, unlike Win32_Processor's "" (QEMU machine).
            if (auto v = t17.str(0x1A); v && !v->empty()) s.s(u"PartNumber", *v);
            if (auto v = t17.str(0x18); v && !v->empty()) s.s(u"SerialNumber", *v);
            if (t17.has(0x16) && t17.word(0x15)) s.i(u"Speed", t17.word(0x15));
            s.i(u"TypeDetail", t17.word(0x13));
        });
    }
}

void computer_system(std::vector<WmiInstance>& out, const WmiHostFacts& f, const std::vector<Structure>& sm) {
    const Structure* t1 = first(sm, 1);
    const Structure* t3 = first(sm, 3);
    const Structure* t23 = first(sm, 23);
    const Structure* t24 = first(sm, 24);
    usize packages = 0;
    for (const auto& s : sm) packages += s.type == 4 ? 1 : 0;
    add(out, u"Win32_ComputerSystem", [&](Setter& s) {
        // Type 24 Hardware Security: 3 (Unknown) when the structure is absent.
        const u8 security = t24 ? t24->byte(0x04) : 0xFF;
        s.i(u"PowerOnPasswordStatus", t24 ? (security >> 6) & 3 : 3);
        s.i(u"KeyboardPasswordStatus", t24 ? (security >> 4) & 3 : 3);
        s.i(u"AdminPasswordStatus", t24 ? (security >> 2) & 3 : 3);
        s.i(u"FrontPanelResetStatus", t24 ? security & 3 : 3);
        // Type 23 System Reset: -1 when absent.
        s.i(u"ResetCount", t23 ? static_cast<i16>(t23->word(0x05)) : -1);
        s.i(u"ResetLimit", t23 ? static_cast<i16>(t23->word(0x07)) : -1);
        s.i(u"PauseAfterReset", t23 && t23->word(0x0B) != 0xFFFF ? i64{t23->word(0x0B)} * 60000 : -1);
        // Constant on both measured machines.
        s.b(u"AutomaticManagedPagefile", true);
        s.b(u"AutomaticResetBootOption", true);
        s.b(u"AutomaticResetCapability", true);
        s.b(u"BootROMSupported", true);
        s.b(u"InfraredSupported", false);
        s.b(u"NetworkServerModeEnabled", true);
        s.i(u"PowerState", 0);
        s.i(u"ResetCapability", 1);
        s.sa(u"Roles", {u"LM_Workstation", u"LM_Server", u"NT"});
        s.s(u"BootupState", u"Normal boot");  // GetSystemMetrics(SM_CLEANBOOT) = 0
        s.s(u"Caption", f.computer_name);
        s.s(u"Name", f.computer_name);
        s.s(u"DNSHostName", f.dns_host_name);
        s.s(u"CreationClassName", u"Win32_ComputerSystem");
        s.s(u"Description", u"AT/AT COMPATIBLE");
        s.i(u"CurrentTimeZone", -f.current_bias_minutes);
        s.b(u"DaylightInEffect", f.daylight_in_effect);
        s.b(u"EnableDaylightSavingsTime", f.dst_enabled);
        s.s(u"Domain", f.workgroup);
        s.s(u"Workgroup", f.workgroup);
        s.b(u"PartOfDomain", false);
        s.i(u"DomainRole", 0);  // Standalone Workstation
        s.b(u"HypervisorPresent", f.hypervisor_present);
        s.i(u"NumberOfLogicalProcessors", f.logical_processors);
        s.i(u"NumberOfProcessors", static_cast<i64>(packages ? packages : 1));
        s.s(u"PrimaryOwnerName", f.registered_owner);
        s.s(u"Status", u"OK");
        s.s(u"SystemType", u"x64-based PC");
        s.u(u"TotalPhysicalMemory", f.total_phys);
        if (!f.user_name.empty()) s.s(u"UserName", f.user_name);
        if (t1) {
            s.so(u"Manufacturer", t1->str(0x04));
            s.so(u"Model", t1->str(0x05));
            if (t1->has(0x18)) s.i(u"WakeUpType", t1->byte(0x18));
            if (t1->has(0x19)) { auto v = t1->str(0x19); if (v && !v->empty()) s.s(u"SystemSKUNumber", *v); }
            if (t1->has(0x1A)) { auto v = t1->str(0x1A); if (v && !v->empty()) s.s(u"SystemFamily", *v); }
        }
        if (t3) {
            s.i(u"ChassisBootupState", t3->byte(0x09));
            s.i(u"PowerSupplyState", t3->byte(0x0A));
            s.i(u"ThermalState", t3->byte(0x0B));
            // Chassis SKU Number follows the contained elements (DSP0134 7.4).
            const usize sku_off = 0x15 + usize{t3->byte(0x13)} * t3->byte(0x14);
            if (t3->has(sku_off)) { auto v = t3->str(sku_off); if (v && !v->empty()) s.s(u"ChassisSKUNumber", *v); }
            // PCSystemType from the enclosure type (Learn Win32_ComputerSystem):
            // portable/laptop/notebook/handheld/sub-notebook/convertible/detachable
            // -> 2 Mobile, otherwise 1 Desktop.
            const u8 enclosure = t3->byte(0x05) & 0x7F;
            const bool mobile = enclosure == 0x08 || enclosure == 0x09 || enclosure == 0x0A ||
                                enclosure == 0x0B || enclosure == 0x0E || enclosure == 0x1F ||
                                enclosure == 0x20 || enclosure == 0x1E;
            s.i(u"PCSystemType", mobile ? 2 : 1);
            s.i(u"PCSystemTypeEx", mobile ? 2 : 1);
        }
    });
}

std::u16string os_caption(const WmiHostFacts& f) {
    // Windows 11 keeps ProductName "Windows 10 ..." in the registry; WMI's
    // Caption names the release the build belongs to (both measured machines:
    // ProductName "Windows 10 Pro", Caption "Microsoft Windows 11 Pro", 26200).
    std::u16string name = f.product_name;
    if (f.build >= 22000 && name.rfind(u"Windows 10", 0) == 0) name.replace(0, 10, u"Windows 11");
    return u"Microsoft " + name;
}

std::u16string os_name(const WmiHostFacts& f) {
    return os_caption(f) + u"|" + f.windows_directory + u"|";
}

std::u16string os_version(const WmiHostFacts& f) {
    return dec(f.major) + u"." + dec(f.minor) + u"." + dec(f.build);
}

/// Win32_Process, one per process: the Win32 API each property repeats and
/// its unit are measured (tools/oracle_probe/wmi_process_probe.c). The byte
/// counts Learn gives in kilobytes are rounded up.
void processes(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    const auto kb = [](u64 bytes) { return (bytes + 1023) / 1024; };
    for (const WmiProcessFacts& p : f.processes) {
        add(out, u"Win32_Process", [&](Setter& s) {
            // The Idle process has no image; Windows names it here.
            const std::u16string name = p.process_id == 0 ? u"System Idle Process" : p.name;
            s.s(u"Caption", name);
            s.s(u"Description", name);
            s.s(u"Name", name);
            s.so(u"CommandLine", p.command_line);
            s.so(u"ExecutablePath", p.executable_path);
            s.s(u"CreationClassName", u"Win32_Process");
            s.s(u"CSCreationClassName", u"Win32_ComputerSystem");
            s.s(u"CSName", f.computer_name);
            s.s(u"OSCreationClassName", u"Win32_OperatingSystem");
            s.s(u"OSName", os_name(f));
            s.s(u"WindowsVersion", os_version(f));
            s.s(u"Handle", dec(p.process_id));
            s.u(u"ProcessId", p.process_id);
            s.u(u"ParentProcessId", p.parent_process_id);
            s.u(u"SessionId", p.session_id);
            if (p.creation_local_100ns) {
                s.s(u"CreationDate", cim_datetime(p.creation_local_100ns, p.creation_offset_minutes));
            }
            s.u(u"KernelModeTime", p.kernel_time);
            s.u(u"UserModeTime", p.user_time);
            s.u(u"ThreadCount", p.thread_count);
            if (p.handle_count) s.u(u"HandleCount", *p.handle_count);
            s.i(u"Priority", p.base_priority);
            s.u(u"PageFaults", p.page_faults);
            s.u(u"WorkingSetSize", p.working_set);
            s.u(u"PeakWorkingSetSize", kb(p.working_set));
            s.u(u"PageFileUsage", kb(p.page_file_usage));
            s.u(u"PeakPageFileUsage", kb(p.peak_page_file_usage));
            s.u(u"PrivatePageCount", p.page_file_usage);
            if (p.minimum_working_set) s.u(u"MinimumWorkingSetSize", kb(*p.minimum_working_set));
            if (p.maximum_working_set) s.u(u"MaximumWorkingSetSize", kb(*p.maximum_working_set));
            if (p.io) {
                s.u(u"ReadOperationCount", p.io->read_operations);
                s.u(u"ReadTransferCount", p.io->read_bytes);
                s.u(u"WriteOperationCount", p.io->write_operations);
                s.u(u"WriteTransferCount", p.io->write_bytes);
                s.u(u"OtherOperationCount", p.io->other_operations);
                s.u(u"OtherTransferCount", p.io->other_bytes);
            }
            // ExecutionState, InstallDate, Status, TerminationDate: NULL on
            // Windows too.
        });
    }
}

void operating_system(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    add(out, u"Win32_OperatingSystem", [&](Setter& s) {
        const std::u16string caption = os_caption(f);
        const i32 offset = -f.current_bias_minutes;
        s.s(u"BuildNumber", dec(f.build));
        s.s(u"BuildType", u"Multiprocessor Free");
        s.s(u"Caption", caption);
        s.s(u"CodeSet", dec(f.ansi_code_page));
        s.s(u"CountryCode", f.country_code);
        s.s(u"CreationClassName", u"Win32_OperatingSystem");
        s.s(u"CSCreationClassName", u"Win32_ComputerSystem");
        s.s(u"CSName", f.computer_name);
        if (!f.csd_version.empty()) s.s(u"CSDVersion", f.csd_version);
        s.i(u"CurrentTimeZone", offset);
        s.b(u"DataExecutionPrevention_32BitApplications", true);
        s.b(u"DataExecutionPrevention_Available", true);
        s.b(u"DataExecutionPrevention_Drivers", true);
        s.i(u"DataExecutionPrevention_SupportPolicy", 2);  // OptIn, Windows' client default
        s.b(u"Debug", false);
        s.s(u"Description", u"");
        s.b(u"Distributed", false);
        s.i(u"EncryptionLevel", 256);
        s.i(u"ForegroundApplicationBoost", 2);
        s.u(u"FreePhysicalMemory", f.avail_phys / 1024);
        s.u(u"FreeVirtualMemory", f.avail_page_file / 1024);
        s.u(u"TotalVisibleMemorySize", f.total_phys / 1024);
        s.u(u"TotalVirtualMemorySize", f.total_page_file / 1024);
        s.u(u"MaxProcessMemorySize", f.total_virtual / 1024);
        if (f.install_time_100ns) s.s(u"InstallDate", cim_datetime(*f.install_time_100ns, offset));
        if (f.boot_time_100ns) s.s(u"LastBootUpTime", cim_datetime(f.boot_time_100ns, offset));
        if (f.local_time_100ns) s.s(u"LocalDateTime", cim_datetime(f.local_time_100ns, offset));
        s.s(u"Locale", hex(f.locale & 0xFFFF, 4));
        s.s(u"Manufacturer", u"Microsoft Corporation");
        s.i(u"MaxNumberOfProcesses", -1);
        if (!f.mui_languages.empty()) s.sa(u"MUILanguages", f.mui_languages);
        s.s(u"Name", os_name(f));
        s.i(u"NumberOfLicensedUsers", 0);
        if (f.number_of_processes) s.i(u"NumberOfProcesses", f.number_of_processes);
        s.i(u"OperatingSystemSKU", f.sku);
        if (f.registered_organization) s.s(u"Organization", *f.registered_organization);
        s.s(u"OSArchitecture", u"64-bit");
        s.i(u"OSLanguage", f.ui_language);
        s.i(u"OSProductSuite", f.product_suite);
        s.i(u"OSType", 18);  // WINNT
        s.b(u"PortableOperatingSystem", false);
        s.b(u"Primary", true);
        s.i(u"ProductType", f.product_type);
        s.s(u"RegisteredUser", f.registered_owner);
        s.s(u"SerialNumber", f.product_id);
        s.i(u"ServicePackMajorVersion", 0);
        s.i(u"ServicePackMinorVersion", 0);
        s.s(u"Status", u"OK");
        s.i(u"SuiteMask", f.suite_mask);
        s.s(u"SystemDirectory", f.system_directory);
        s.s(u"SystemDrive", f.system_drive);
        s.s(u"Version", os_version(f));
        s.s(u"WindowsDirectory", f.windows_directory);
    });
}

void video(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    usize n = 1;
    for (const auto& a : f.adapters) {
        add(out, u"Win32_VideoController", [&](Setter& s) {
            // AdapterRAM is a uint32: Windows reports 0xFFF00000 for 4 GB and more.
            s.i(u"AdapterRAM", static_cast<i32>(std::min<u64>(a.dedicated_video_memory, 0xFFF00000ull)));
            // The driver package's class-key values (winoracle: AdapterCompatibility =
            // ProviderName, AdapterDACType = HardwareInformation.DacType, InfFilename =
            // InfPath; DriverDate = DriverDateData as "YYYYMMDD000000.000000-000").
            if (!a.provider_name.empty()) s.s(u"AdapterCompatibility", a.provider_name);
            if (!a.dac_type.empty()) s.s(u"AdapterDACType", a.dac_type);
            if (!a.inf_path.empty()) s.s(u"InfFilename", a.inf_path);
            if (!a.inf_section.empty()) s.s(u"InfSection", a.inf_section);
            if (a.driver_date != 0) {
                const std::u16string stamp = cim_datetime(a.driver_date, 0);
                // Driver dates carry the "-000" offset form.
                s.s(u"DriverDate", stamp.substr(0, 8) + u"000000.000000-000");
            }
            s.i(u"Availability", 3);
            s.s(u"Caption", a.name);
            s.s(u"Description", a.name);
            s.s(u"Name", a.name);
            s.s(u"VideoProcessor", a.name);
            s.i(u"ConfigManagerErrorCode", 0);
            s.b(u"ConfigManagerUserConfig", false);
            s.s(u"CreationClassName", u"Win32_VideoController");
            if (a.width) {
                const u64 colors = u64{1} << a.bits_per_pixel;
                s.i(u"CurrentBitsPerPixel", a.bits_per_pixel);
                s.i(u"CurrentHorizontalResolution", a.width);
                s.i(u"CurrentVerticalResolution", a.height);
                s.u(u"CurrentNumberOfColors", colors);
                s.i(u"CurrentNumberOfColumns", 0);
                s.i(u"CurrentNumberOfRows", 0);
                if (a.refresh_hz) {
                    // The output's one mode rate bounds the range.
                    s.i(u"CurrentRefreshRate", a.refresh_hz);
                    s.i(u"MaxRefreshRate", a.refresh_hz);
                    s.i(u"MinRefreshRate", a.refresh_hz);
                }
                s.i(u"CurrentScanMode", 4);  // Non Interlaced
                s.s(u"VideoModeDescription", dec(a.width) + u" x " + dec(a.height) + u" x " + dec(colors) + u" colors");
            }
            s.s(u"DeviceID", u"VideoController" + dec(n));
            s.i(u"DitherType", 0);
            if (a.driver_version) {
                const u64 v = a.driver_version;
                s.s(u"DriverVersion", dec(v >> 48) + u"." + dec((v >> 32) & 0xFFFF) + u"." +
                                          dec((v >> 16) & 0xFFFF) + u"." + dec(v & 0xFFFF));
            }
            s.b(u"Monochrome", false);
            s.s(u"PNPDeviceID", a.pnp_device_id);
            s.s(u"Status", u"OK");
            s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
            s.s(u"SystemName", f.computer_name);
            s.i(u"VideoArchitecture", 5);  // VGA
            s.i(u"VideoMemoryType", 2);    // Unknown
        });
        ++n;
    }
}

void desktop_monitor(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    if (f.adapters.empty() || f.adapters.front().width == 0) return;
    add(out, u"Win32_DesktopMonitor", [&](Setter& s) {
        s.i(u"Availability", 8);
        s.s(u"Caption", u"Generic PnP Monitor");
        s.s(u"Description", u"Generic PnP Monitor");
        s.s(u"Name", u"Generic PnP Monitor");
        s.s(u"MonitorType", u"Generic PnP Monitor");
        s.s(u"MonitorManufacturer", u"(Standard monitor types)");
        s.i(u"ConfigManagerErrorCode", 0);
        s.b(u"ConfigManagerUserConfig", false);
        s.s(u"CreationClassName", u"Win32_DesktopMonitor");
        s.s(u"DeviceID", u"DesktopMonitor1");
        s.i(u"PixelsPerXLogicalInch", f.dpi);
        s.i(u"PixelsPerYLogicalInch", f.dpi);
        s.s(u"Status", u"OK");
        s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
        s.s(u"SystemName", f.computer_name);
    });
}

void logical_disks(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    constexpr u32 FILE_FILE_COMPRESSION = 0x10, FILE_VOLUME_QUOTAS = 0x20,
                  FILE_VOLUME_IS_COMPRESSED = 0x8000;
    for (const auto& d : f.drives) {
        add(out, u"Win32_LogicalDisk", [&](Setter& s) {
            const std::u16string id{static_cast<char16_t>(d.letter), u':'};
            s.i(u"Access", 0);
            s.s(u"Caption", id);
            s.s(u"DeviceID", id);
            s.s(u"Name", id);
            s.b(u"Compressed", (d.filesystem_flags & FILE_VOLUME_IS_COMPRESSED) != 0);
            s.s(u"CreationClassName", u"Win32_LogicalDisk");
            static constexpr const char16_t* kDescriptions[] = {
                nullptr, nullptr, u"Removable Disk", u"Local Fixed Disk", u"Network Connection",
                u"CD-ROM Disc", u"RAM Disk"};
            if (d.drive_type < std::size(kDescriptions) && kDescriptions[d.drive_type]) {
                s.s(u"Description", kDescriptions[d.drive_type]);
            }
            s.i(u"DriveType", d.drive_type);
            s.s(u"FileSystem", d.filesystem);
            s.u(u"FreeSpace", d.free_bytes);
            s.u(u"Size", d.total_bytes);
            s.i(u"MaximumComponentLength", d.max_component_length);
            if (d.drive_type == 3) s.i(u"MediaType", 12);  // FixedMedia
            const bool quotas = (d.filesystem_flags & FILE_VOLUME_QUOTAS) != 0;
            s.b(u"SupportsDiskQuotas", quotas);
            if (quotas) {
                s.b(u"QuotasDisabled", true);
                s.b(u"QuotasIncomplete", false);
                s.b(u"QuotasRebuilding", false);
            }
            s.b(u"SupportsFileBasedCompression", (d.filesystem_flags & FILE_FILE_COMPRESSION) != 0);
            s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
            s.s(u"SystemName", f.computer_name);
            s.b(u"VolumeDirty", false);
            s.s(u"VolumeName", d.label);
            s.s(u"VolumeSerialNumber", hex(d.serial, 8));
        });
    }
}

void disk_drives(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    usize index = 0;
    for (const auto& d : f.disks) {
        if (d.size_bytes == 0 || d.bytes_per_sector == 0) continue;
        add(out, u"Win32_DiskDrive", [&](Setter& s) {
            // The geometry IOCTL_DISK_GET_DRIVE_GEOMETRY reports for
            // \\.\PhysicalDrive0 (device_io_control.cpp): 255 x 63.
            constexpr u64 kHeads = 255, kSectors = 63;
            const u64 cylinders = d.size_bytes / (kHeads * kSectors * d.bytes_per_sector);
            const std::u16string id = u"\\\\.\\PHYSICALDRIVE" + dec(index);
            s.i(u"BytesPerSector", d.bytes_per_sector);
            s.ia(u"Capabilities", {3, 4});
            s.sa(u"CapabilityDescriptions", {u"Random Access", u"Supports Writing"});
            s.s(u"Caption", d.model);
            s.s(u"Model", d.model);
            s.i(u"ConfigManagerErrorCode", 0);
            s.b(u"ConfigManagerUserConfig", false);
            s.s(u"CreationClassName", u"Win32_DiskDrive");
            s.s(u"Description", u"Disk drive");
            s.s(u"DeviceID", id);
            s.s(u"Name", id);
            s.s(u"FirmwareRevision", d.firmware);
            s.i(u"Index", static_cast<i64>(index));
            if (!d.interface_type.empty()) s.s(u"InterfaceType", d.interface_type);
            s.s(u"Manufacturer", u"(Standard disk drives)");
            s.b(u"MediaLoaded", true);
            s.s(u"MediaType", u"Fixed hard disk media");
            s.i(u"SectorsPerTrack", kSectors);
            s.s(u"SerialNumber", d.serial);
            s.u(u"Size", cylinders * kHeads * kSectors * d.bytes_per_sector);
            s.s(u"Status", u"OK");
            s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
            s.s(u"SystemName", f.computer_name);
            s.u(u"TotalCylinders", cylinders);
            s.i(u"TotalHeads", kHeads);
            s.u(u"TotalSectors", cylinders * kHeads * kSectors);
            s.u(u"TotalTracks", cylinders * kHeads);
            s.i(u"TracksPerCylinder", kHeads);
            s.i(u"Partitions", static_cast<i64>(d.partitions.size()));
        });
        ++index;
    }
}

// --- object references -----------------------------------------------------------

/// A key value inside an object path: quoted, with '\' and '"' escaped.
std::u16string quoted(std::u16string_view v) {
    std::u16string out = u"\"";
    for (const char16_t c : v) {
        if (c == u'\\' || c == u'"') out.push_back(u'\\');
        out.push_back(c);
    }
    return out + u"\"";
}

/// The full path Windows stores in CIM_Dependency references
/// (wmi_refs: \\SERVER\root\cimv2:Win32_DiskDrive.DeviceID="\\\\.\\PHYSICALDRIVE0").
std::u16string cimv2_ref(const WmiHostFacts& f, std::u16string_view cls, std::u16string_view id) {
    return u"\\\\" + f.computer_name + u"\\root\\cimv2:" + std::u16string(cls) + u".DeviceID=" + quoted(id);
}

std::u16string drive_root(char letter) { return {static_cast<char16_t>(letter), u':', u'\\'}; }

std::u16string partition_id(usize disk, usize part) {
    return u"Disk #" + dec(disk) + u", Partition #" + dec(part);
}

/// Win32_Volume lists the local volumes: every drive but a network one.
bool local_volume(const WmiDriveFacts& d) { return d.drive_type != 4 && !d.volume_guid_path.empty(); }

void volumes(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    constexpr u32 FILE_FILE_COMPRESSION = 0x10, FILE_VOLUME_QUOTAS = 0x20,
                  FILE_VOLUME_IS_COMPRESSED = 0x8000;
    for (const auto& d : f.drives) {
        if (!local_volume(d)) continue;
        add(out, u"Win32_Volume", [&](Setter& s) {
            s.b(u"Automount", true);
            if (d.bytes_per_cluster) s.u(u"BlockSize", d.bytes_per_cluster);
            s.b(u"BootVolume", d.system_drive);
            s.u(u"Capacity", d.total_bytes);
            s.s(u"Caption", drive_root(d.letter));
            s.s(u"Name", drive_root(d.letter));
            s.b(u"Compressed", (d.filesystem_flags & FILE_VOLUME_IS_COMPRESSED) != 0);
            s.s(u"DeviceID", d.volume_guid_path);
            s.b(u"DirtyBitSet", false);
            s.s(u"DriveLetter", std::u16string{static_cast<char16_t>(d.letter), u':'});
            s.i(u"DriveType", d.drive_type);
            s.s(u"FileSystem", d.filesystem);
            s.u(u"FreeSpace", d.free_bytes);
            s.b(u"IndexingEnabled", d.filesystem == u"NTFS");
            // An unlabelled volume's Label is NULL (wmi_more: label null=True).
            if (!d.label.empty()) s.s(u"Label", d.label);
            s.i(u"MaximumFileNameLength", d.max_component_length);
            s.b(u"PageFilePresent", d.system_drive);
            const bool quotas = (d.filesystem_flags & FILE_VOLUME_QUOTAS) != 0;
            s.b(u"SupportsDiskQuotas", quotas);
            if (quotas) {
                s.b(u"QuotasEnabled", false);
                s.b(u"QuotasIncomplete", false);
                s.b(u"QuotasRebuilding", false);
            }
            s.i(u"SerialNumber", d.serial);
            s.b(u"SupportsFileBasedCompression", (d.filesystem_flags & FILE_FILE_COMPRESSION) != 0);
            s.s(u"SystemName", f.computer_name);
            // The EFI system partition's volume is the system volume, not C:.
            s.b(u"SystemVolume", false);
        });
    }
}

void mount_points(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    for (const auto& d : f.drives) {
        if (!local_volume(d)) continue;
        // Relative references (wmi_refs: Win32_Directory.Name="C:\\").
        add(out, u"Win32_MountPoint", [&](Setter& s) {
            s.s(u"Directory", u"Win32_Directory.Name=" + quoted(drive_root(d.letter)));
            s.s(u"Volume", u"Win32_Volume.DeviceID=" + quoted(d.volume_guid_path));
        });
    }
}

void partitions(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    usize disk_index = 0;
    for (const auto& disk : f.disks) {
        if (disk.size_bytes == 0 || disk.bytes_per_sector == 0) continue;
        for (usize i = 0; i < disk.partitions.size(); ++i) {
            const auto& p = disk.partitions[i];
            const std::u16string id = partition_id(disk_index, i);
            add(out, u"Win32_DiskPartition", [&](Setter& s) {
                s.u(u"BlockSize", disk.bytes_per_sector);
                s.b(u"Bootable", p.boot);
                s.b(u"BootPartition", p.boot);
                s.s(u"Caption", id);
                s.s(u"Name", id);
                s.s(u"DeviceID", id);
                s.s(u"CreationClassName", u"Win32_DiskPartition");
                s.s(u"Description", p.type);
                s.s(u"Type", p.type);
                s.i(u"DiskIndex", static_cast<i64>(disk_index));
                s.i(u"Index", static_cast<i64>(i));
                s.u(u"NumberOfBlocks", p.size / disk.bytes_per_sector);
                s.b(u"PrimaryPartition", true);
                s.u(u"Size", p.size);
                s.u(u"StartingOffset", p.offset);
                s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
                s.s(u"SystemName", f.computer_name);
            });
            add(out, u"Win32_DiskDriveToDiskPartition", [&](Setter& s) {
                s.s(u"Antecedent", cimv2_ref(f, u"Win32_DiskDrive", u"\\\\.\\PHYSICALDRIVE" + dec(disk_index)));
                s.s(u"Dependent", cimv2_ref(f, u"Win32_DiskPartition", id));
            });
            if (p.letter == 0) continue;
            add(out, u"Win32_LogicalDiskToPartition", [&](Setter& s) {
                s.s(u"Antecedent", cimv2_ref(f, u"Win32_DiskPartition", id));
                s.s(u"Dependent", cimv2_ref(f, u"Win32_LogicalDisk",
                                            std::u16string{static_cast<char16_t>(p.letter), u':'}));
                s.u(u"StartingAddress", p.offset);
                s.u(u"EndingAddress", p.offset + p.size - 1);
            });
        }
        ++disk_index;
    }
}

void network_adapters(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    constexpr u32 IF_TYPE_ETHERNET_CSMACD = 6, IF_TYPE_IEEE80211 = 71;
    for (const auto& a : f.net_adapters) {
        add(out, u"Win32_NetworkAdapter", [&](Setter& s) {
            // Windows' Index is the adapter's Control\Class\{4d36e972-...}
            // instance; Vitreo has no such keys, so it is the interface index.
            char caption[16];
            std::snprintf(caption, sizeof(caption), "[%08u] ", a.if_index);
            // Wi-Fi reports as Ethernet too (NDIS presents 802.11 as 802.3).
            if (a.if_type == IF_TYPE_ETHERNET_CSMACD || a.if_type == IF_TYPE_IEEE80211) {
                s.s(u"AdapterType", u"Ethernet 802.3");
                s.i(u"AdapterTypeId", 0);
            }
            s.i(u"Availability", 3);
            s.s(u"Caption", widen(caption) + a.description);
            s.i(u"ConfigManagerErrorCode", 0);
            s.b(u"ConfigManagerUserConfig", false);
            s.s(u"CreationClassName", u"Win32_NetworkAdapter");
            s.s(u"Description", a.description);
            s.s(u"DeviceID", dec(a.if_index));
            s.i(u"Index", a.if_index);
            s.b(u"Installed", true);
            s.i(u"InterfaceIndex", a.if_index);
            if (a.mac.size() == 6) {
                std::u16string mac;
                for (usize i = 0; i < 6; ++i) mac += (i ? u":" : u"") + hex(a.mac[i], 2);
                s.s(u"MACAddress", mac);
            }
            s.i(u"MaxNumberControlled", 0);
            s.s(u"Name", a.description);
            s.s(u"ProductName", a.description);
            // Only a network connection (an ncpa.cpl entry) has these.
            if (a.connection) {
                s.s(u"GUID", a.guid);
                s.s(u"NetConnectionID", a.friendly_name);
                s.i(u"NetConnectionStatus", a.up ? 2 : 7);  // Connected / Media disconnected
                s.b(u"NetEnabled", true);
                s.u(u"Speed", a.up ? a.link_speed : 0x7FFFFFFFFFFFFFFFull);
            }
            s.b(u"PhysicalAdapter", a.hardware);
            s.b(u"PowerManagementSupported", false);
            s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
            s.s(u"SystemName", f.computer_name);
            if (f.boot_time_100ns) s.s(u"TimeOfLastReset", cim_datetime(f.boot_time_100ns, -f.current_bias_minutes));
        });
    }
}

void pnp_entities(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    for (const auto& d : f.pnp_devices) {
        add(out, u"Win32_PnPEntity", [&](Setter& s) {
            const std::u16string& name = d.friendly_name.empty() ? d.description : d.friendly_name;
            if (!name.empty()) {
                s.s(u"Caption", name);
                s.s(u"Name", name);
            }
            if (!d.class_guid.empty()) s.s(u"ClassGuid", d.class_guid);
            s.i(u"ConfigManagerErrorCode", d.problem);
            s.b(u"ConfigManagerUserConfig", false);
            s.s(u"CreationClassName", u"Win32_PnPEntity");
            if (!d.description.empty()) s.s(u"Description", d.description);
            s.s(u"DeviceID", d.instance_id);
            s.s(u"PNPDeviceID", d.instance_id);
            if (!d.hardware_ids.empty()) s.sa(u"HardwareID", d.hardware_ids);
            if (!d.manufacturer.empty()) s.s(u"Manufacturer", d.manufacturer);
            if (!d.class_name.empty()) s.s(u"PNPClass", d.class_name);
            s.b(u"Present", true);
            s.s(u"Status", d.problem == 0 ? u"OK" : u"Error");
            s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
            s.s(u"SystemName", f.computer_name);
        });
    }
}

/// Win32_SoundDevice: the devnodes of the MEDIA setup class.
void sound_devices(std::vector<WmiInstance>& out, const WmiHostFacts& f) {
    for (const auto& d : f.pnp_devices) {
        if (!ascii_iequals(d.class_name, u"MEDIA")) continue;
        add(out, u"Win32_SoundDevice", [&](Setter& s) {
            const std::u16string& name = d.friendly_name.empty() ? d.description : d.friendly_name;
            s.s(u"Caption", name);
            s.s(u"Description", name);
            s.s(u"Name", name);
            s.s(u"ProductName", name);
            s.i(u"ConfigManagerErrorCode", d.problem);
            s.b(u"ConfigManagerUserConfig", false);
            s.s(u"CreationClassName", u"Win32_SoundDevice");
            s.s(u"DeviceID", d.instance_id);
            s.s(u"PNPDeviceID", d.instance_id);
            if (!d.manufacturer.empty()) s.s(u"Manufacturer", d.manufacturer);
            s.s(u"Status", d.problem == 0 ? u"OK" : u"Error");
            s.i(u"StatusInfo", 3);  // Enabled
            s.s(u"SystemCreationClassName", u"Win32_ComputerSystem");
            s.s(u"SystemName", f.computer_name);
        });
    }
}

} // namespace

std::vector<WmiPartitionFacts> system_disk_partitions(u64 disk_bytes, u32 bytes_per_sector,
                                                      const std::vector<WmiDriveFacts>& drives) {
    // A 100 MB EFI system partition at 1 MB, then the 16 MB MSR, which is no
    // Win32_DiskPartition, then Windows (measured offsets 1048576, 122683392).
    constexpr u64 kMiB = 1ull << 20, kWindowsOffset = 117 * kMiB;
    std::vector<WmiPartitionFacts> out;
    if (bytes_per_sector == 0 || disk_bytes <= kWindowsOffset) return out;
    out.push_back({u"GPT: System", kMiB, 100 * kMiB, true, 0});
    const auto c = std::find_if(drives.begin(), drives.end(),
                                [](const WmiDriveFacts& d) { return d.letter == 'C' && d.drive_type == 3; });
    if (c == drives.end() || c->total_bytes == 0) return out;
    // NTFS keeps its backup boot sector past the last cluster, so the
    // partition is one cluster larger than the volume (535782490112 vs
    // Capacity 535782486016).
    const u64 cluster = c->bytes_per_cluster ? c->bytes_per_cluster : 4096;
    u64 size = (c->total_bytes + cluster - 1) / cluster * cluster + cluster;
    size = std::min(size, (disk_bytes - kWindowsOffset) / bytes_per_sector * bytes_per_sector);
    out.push_back({u"GPT: Basic Data", kWindowsOffset, size, false, 'C'});
    return out;
}

bool wmi_class_unmodeled(std::u16string_view cls) {
    (void)cls;
    return false;
}

std::string_view wmi_class_null_properties(std::u16string_view cls) {
    if (ascii_iequals(cls, u"Win32_Process")) {
        return "VirtualSize, PeakVirtualSize, Quota*PoolUsage; HandleCount and I/O counts of "
               "other processes";
    }
    return {};
}

std::u16string cim_datetime(u64 filetime_100ns, i32 utc_offset_minutes) {
    // FILETIME (local) -> calendar fields.
    constexpr u64 kEpochDiff = kFiletimeUnixEpochTicks;  // 1601 -> 1970 in 100 ns
    const i64 unix_100ns = static_cast<i64>(filetime_100ns) - static_cast<i64>(kEpochDiff);
    const std::time_t secs = static_cast<std::time_t>(unix_100ns / 10000000);
    const u32 micros = static_cast<u32>((unix_100ns % 10000000) / 10);
    std::tm tm{};
    gmtime_r(&secs, &tm);
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d%02d%02d%02d.%06u%c%03d", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, micros,
                  utc_offset_minutes < 0 ? '-' : '+', std::abs(utc_offset_minutes));
    return widen(buf);
}

std::vector<WmiInstance> build_wmi_instances(const WmiHostFacts& f, std::u16string_view ns) {
    std::vector<WmiInstance> out;
    if (!ascii_iequals(ns, u"ROOT\\CIMV2")) return out;  // SecurityCenter2: no products registered
    const auto sm = parse_smbios(f.smbios);
    processor(out, f, sm);
    video(out, f);
    computer_system(out, f, sm);
    product(out, sm);
    operating_system(out, f);
    bios(out, f, sm);
    baseboard(out, sm);
    physical_memory(out, sm);
    disk_drives(out, f);
    logical_disks(out, f);
    desktop_monitor(out, f);
    volumes(out, f);
    mount_points(out, f);
    partitions(out, f);
    network_adapters(out, f);
    pnp_entities(out, f);
    sound_devices(out, f);
    processes(out, f);
    return out;
}

} // namespace vitreo::winapi::ole32
