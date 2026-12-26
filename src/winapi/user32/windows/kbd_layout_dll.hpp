// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file kbd_layout_dll.hpp
/// @brief The keyboard-layout DLL (KBDUS.DLL) and the registry entries that
///        name it.
///
/// A program that reads keyboard layouts itself (GTK's GDK, for one) follows
/// HKLM\SYSTEM\CurrentControlSet\Control\Keyboard Layouts\<KLID>\Layout File,
/// loads that DLL from the system directory and calls KbdLayerDescriptor for
/// the KBDTABLES (SDK um/kbd.h). Layout measured on Windows 11
/// (tools/oracle_probe/kbd_layout_probe.c ->
/// tests/oracle_data/kbd_layout_probe{32,64}.expected): KBDUS.DLL exports
/// only KbdLayerDescriptor (@1); a 32-bit process on 64-bit Windows gets the
/// WOW64 build, whose tables use 64-bit pointers (KBD_LONG_POINTER), so the
/// tables have one layout for both bitnesses. The table content is generated
/// from public sources (tools/generate_kbd_tables.sh: the WDK sample KBDUS
/// layout built against the SDK kbd.h -> kbd_tables.inc); no Windows layout
/// DLL is used. Vitreo reports the US layout only (kbd_layout.hpp), so
/// KBDUS.DLL is the one layout DLL and 00000409 the one layout key.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"

#include <vector>

namespace vitreo::capsule {
class Registry;
}

namespace vitreo::winapi::kbd_dll {

/// The KBDTABLES and every table it points at, laid out for guest address
/// @p base; @p tables_offset receives the KBDTABLES' offset in the block.
[[nodiscard]] std::vector<u8> build_us_tables(u64 base, u64& tables_offset);

/// kbdus.dll's exports.
[[nodiscard]] DllExports create_kbdus_thunks();

/// Keyboard Layouts\00000409 (Layout File, Layout Text, Layout Display Name)
/// and HKCU\Keyboard Layout\Preload ("1" = 00000409) / Substitutes.
void publish_keyboard_layout_registry(capsule::Registry& registry);

} // namespace vitreo::winapi::kbd_dll
