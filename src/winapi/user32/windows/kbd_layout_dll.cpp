// SPDX-License-Identifier: LGPL-2.1-only
/// @file kbd_layout_dll.cpp
/// @brief KBDUS.DLL's KbdLayerDescriptor and the keyboard-layout registry
///        entries (see kbd_layout_dll.hpp).

#include "winapi/user32/windows/kbd_layout_dll.hpp"

#include "capsule/registry/registry.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace vitreo::winapi::kbd_dll {

namespace {

struct VkToBit { u8 vk; u8 bits; };
struct WchTable { u8 n; u8 cb; };
struct WchRow { u8 table; u8 vk; u8 attr; u16 wch[8]; };
struct DeadKeyRow { u32 both; u16 composed; u16 flags; };
struct KeyName { u8 vsc; const char16_t* name; };
struct VscVk { u8 vsc; u16 vk; };

#include "kbd_tables.inc"

/// kbd.h structures at KBD_LONG_POINTER width (8 for both guest bitnesses).
constexpr u64 kPtr = 8;

struct Writer {
    std::vector<u8> bytes;
    u64 base;
    u64 align(u64 a) {
        while (bytes.size() % a) bytes.push_back(0);
        return base + bytes.size();
    }
    u64 put(const void* data, usize n, u64 a = 1) {
        const u64 at = align(a);
        const auto* p = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), p, p + n);
        return at;
    }
    template <typename T> u64 put_value(T v, u64 a = sizeof(T)) { return put(&v, sizeof v, a); }
    void patch(u64 address, u64 value, usize size) { std::memcpy(bytes.data() + (address - base), &value, size); }
    u64 wstring(const char16_t* s) {
        const u64 at = align(2);
        for (; *s; ++s) put_value<u16>(*s);
        put_value<u16>(0);
        return at;
    }
};

}  // namespace

std::vector<u8> build_us_tables(u64 base, u64& tables_offset) {
    Writer w{{}, base};
    // MODIFIERS: pVkToBit, WORD wMaxModBits, BYTE ModNumber[].
    const u64 vk_to_bits = w.align(kPtr);
    for (const VkToBit& b : kVkToBits) { w.put_value<u8>(b.vk); w.put_value<u8>(b.bits); }
    w.put_value<u16>(0, 1);  // terminator {0, 0}
    const u64 modifiers = w.put_value<u64>(vk_to_bits, kPtr);
    w.put_value<u16>(kMaxModBits);
    for (u8 m : kModNumber) w.put_value<u8>(m);
    // VK_TO_WCHARSn rows per table, then the VK_TO_WCHAR_TABLE array.
    std::vector<u64> table_rows;
    for (usize t = 0; t < std::size(kWchTables); ++t) {
        table_rows.push_back(w.align(2));
        for (const WchRow& r : kWchRows) {
            if (r.table != t) continue;
            w.put_value<u8>(r.vk);
            w.put_value<u8>(r.attr);
            for (u8 k = 0; k < kWchTables[t].n; ++k) w.put_value<u16>(r.wch[k], 1);
        }
        for (u8 k = 0; k < kWchTables[t].cb; ++k) w.put_value<u8>(0);  // terminator row
    }
    const u64 wch_tables = w.align(kPtr);
    for (usize t = 0; t < std::size(kWchTables); ++t) {
        w.put_value<u64>(table_rows[t], kPtr);
        w.put_value<u8>(kWchTables[t].n);
        w.put_value<u8>(kWchTables[t].cb);
    }
    w.put_value<u64>(0, kPtr);  // terminator {NULL, 0, 0}
    w.put_value<u8>(0);
    w.put_value<u8>(0);
    // DEADKEY[] (none for US: pDeadKey NULL).
    u64 dead_keys = 0;
    if (kDeadKeys[0].both != 0) {
        dead_keys = w.align(4);
        for (const DeadKeyRow& d : kDeadKeys) {
            w.put_value<u32>(d.both);
            w.put_value<u16>(d.composed);
            w.put_value<u16>(d.flags);
            if (d.both == 0) break;
        }
    }
    // VSC_LPWSTR[]: BYTE vsc, pointer.
    const auto names = [&](const KeyName* list, usize n) -> u64 {
        std::vector<u64> strings;
        for (usize i = 0; i < n; ++i) strings.push_back(w.wstring(list[i].name));
        const u64 at = w.align(kPtr);
        for (usize i = 0; i < n; ++i) {
            w.put_value<u8>(list[i].vsc);
            w.put_value<u64>(strings[i], kPtr);
        }
        w.put_value<u8>(0);
        w.put_value<u64>(0, kPtr);
        return at;
    };
    const u64 key_names = names(kKeyNames, std::size(kKeyNames));
    const u64 key_names_ext = names(kKeyNamesExt, std::size(kKeyNamesExt));
    u64 key_names_dead = 0;
    if (kKeyNamesDead[0] != nullptr) {
        std::vector<u64> strings;
        for (const char16_t* const* d = kKeyNamesDead; *d; ++d) strings.push_back(w.wstring(*d));
        key_names_dead = w.align(kPtr);
        for (u64 s : strings) w.put_value<u64>(s, kPtr);
        w.put_value<u64>(0, kPtr);
    }
    const u64 vsc_to_vk = w.align(2);
    for (u16 v : kVscToVk) w.put_value<u16>(v);
    const auto vsc_vk = [&](const VscVk* list, usize n) -> u64 {
        const u64 at = w.align(2);
        for (usize i = 0; i < n; ++i) {
            w.put_value<u8>(list[i].vsc);
            w.put_value<u8>(0);
            w.put_value<u16>(list[i].vk);
        }
        w.put_value<u32>(0, 2);
        return at;
    };
    const u64 e0 = vsc_vk(kE0, std::size(kE0));
    const u64 e1 = vsc_vk(kE1, std::size(kE1));
    // KBDTABLES (offsets as measured: 0..96, dwSubType at 100, 104 bytes).
    const u64 tables = w.align(kPtr);
    w.put_value<u64>(modifiers, kPtr);
    w.put_value<u64>(wch_tables, kPtr);
    w.put_value<u64>(dead_keys, kPtr);
    w.put_value<u64>(key_names, kPtr);
    w.put_value<u64>(key_names_ext, kPtr);
    w.put_value<u64>(key_names_dead, kPtr);
    w.put_value<u64>(vsc_to_vk, kPtr);
    w.put_value<u8>(static_cast<u8>(std::size(kVscToVk)));
    w.put_value<u64>(e0, kPtr);
    w.put_value<u64>(e1, kPtr);
    w.put_value<u32>(kLocaleFlags);
    w.put_value<u8>(kLgMax);
    w.put_value<u8>(kCbLgEntry);
    w.put_value<u64>(0, kPtr);  // pLigature (none)
    w.put_value<u32>(kType);
    w.put_value<u32>(kSubType);
    w.align(kPtr);
    tables_offset = tables - base;
    return w.bytes;
}

namespace {

/// One block of tables per guest address space, built on first use.
GuestAddr tables_for(GuestMemory& memory) {
    static std::mutex mu;
    static std::map<GuestMemory*, GuestAddr> built;
    std::lock_guard lock(mu);
    if (auto it = built.find(&memory); it != built.end()) return it->second;
    u64 offset = 0;
    const usize size = (build_us_tables(0, offset).size() + 0xFFF) & ~usize{0xFFF};
    // Below 4 GiB: a 32-bit caller receives the address in EAX.
    const GuestAddr block = memory.map_first_fit(0x10000, size, MemoryProtection::ReadWrite);
    if (block == 0) return 0;
    const std::vector<u8> bytes = build_us_tables(block, offset);
    (void)memory.write_bytes(block, reinterpret_cast<const Byte*>(bytes.data()), bytes.size());
    built[&memory] = block + offset;
    return block + offset;
}

// PKBDTABLES KbdLayerDescriptor(VOID)
void kbdus_KbdLayerDescriptor(Marshaler& m) { m.set_return(tables_for(m.memory())); }

}  // namespace

DllExports create_kbdus_thunks() {
    DllExports exports;
    // The DLL's one export, ordinal 1 (kbd_layout_probe "export dir").
    exports.entries.push_back({"KbdLayerDescriptor", 1, kbdus_KbdLayerDescriptor, 0});
    return exports;
}

void publish_keyboard_layout_registry(capsule::Registry& registry) {
    using capsule::RegType;
    using capsule::RegValue;
    // kbd_layout_probe: the US layout key holds Layout File, Layout Text and
    // Layout Display Name (no Layout Id: that names layout variants).
    // Values in Windows' enumeration order; the key is rebuilt so an older
    // capsule's order does not survive.
    if (auto layouts = registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                         L"SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts", true);
        layouts.is_ok()) {
        (void)registry.delete_key(layouts.value(), L"00000409");
        if (auto key = registry.open_key(layouts.value(), L"00000409", true); key.is_ok()) {
            (void)registry.set_value(key.value(), L"Layout Display Name",
                                     RegValue{RegType::ExpandSz, {std::wstring(L"@%SystemRoot%\\system32\\input.dll,-5000")}});
            (void)registry.set_value(key.value(), L"Layout File", RegValue{RegType::Sz, {std::wstring(L"KBDUS.DLL")}});
            (void)registry.set_value(key.value(), L"Layout Text", RegValue{RegType::Sz, {std::wstring(L"US")}});
            registry.close_key(key.value());
        }
        registry.close_key(layouts.value());
    }
    if (auto key = registry.open_key(capsule::HKEY_CURRENT_USER, L"Keyboard Layout\\Preload", true); key.is_ok()) {
        (void)registry.set_value(key.value(), L"1", RegValue{RegType::Sz, {std::wstring(L"00000409")}});
        registry.close_key(key.value());
    }
    if (auto key = registry.open_key(capsule::HKEY_CURRENT_USER, L"Keyboard Layout\\Substitutes", true); key.is_ok())
        registry.close_key(key.value());
}

} // namespace vitreo::winapi::kbd_dll
