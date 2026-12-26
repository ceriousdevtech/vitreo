#pragma once
/// @file riched20.hpp
/// @brief Riched20.dll and Riched32.dll -- the Rich Edit 2.0/3.0 module and
/// the Rich Edit 1.0 host (Learn "About Rich Edit Controls": RichEdit20A /
/// RichEdit20W in Riched20.dll, RICHEDIT in Riched32.dll). Their windows are
/// user32's rich edit control (control_richedit.cpp).
///
/// Contract sources (Windows 11 26100, x86 and x64):
///  - export tables of System32 / SysWOW64 riched20.dll and riched32.dll
///    (llvm-objdump -p): riched20 exports ordinals 2-10 only (no
///    DllGetVersion); riched32 exports nothing;
///  - tests/oracle_data/richedit_classes_probe{32,64}.expected
///    (tools/oracle_probe/richedit_classes_probe.c): loading riched20 registers
///    RichEdit20W and RichEdit20A (style 0x4088, pointer-sized window extra,
///    COLOR_WINDOW + 1, no cursor); RichEdit20A's procedure is
///    RichEditANSIWndProc, RichEdit20W's an unexported one; loading riched32
///    registers RICHEDIT with RichEdit10ANSIWndProc; each unload removes its
///    classes;
///  - x86 argument bytes from each export's return instruction
///    (REExtendedRegisterClass: ret, 0 bytes).

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"

#include <functional>
#include <string_view>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline riched20 {

struct RichEditModuleServices {
    /// The rich edit class procedure for windows of @p base_class.
    std::function<void(Marshaler&, std::wstring_view base_class, bool ansi)> control_proc;
    /// Register @p class_name (Unicode or ANSI class) with @p wndproc.
    std::function<void(std::wstring_view class_name, bool unicode, GuestAddr module_base, GuestAddr wndproc)>
        register_class;
    /// Unregister @p class_name; false when windows of it still exist.
    std::function<bool(std::wstring_view class_name, GuestAddr module_base)> unregister_class;
    /// The callable address of @p dll's export or internal entry @p name.
    std::function<GuestAddr(const char* dll, const char* name)> export_address;
    /// Publish @p dll's IID_* data exports (riched20: ordinals 2, 3, 5, 6, 7).
    std::function<void(const char* dll)> publish_interface_ids;
};

/// Class styles and brush (richedit_classes_probe "riched20" lines).
inline constexpr u32 kRichEditClassStyle = 0x4088;
inline constexpr u64 kRichEditClassBrush = 6;   // COLOR_WINDOW + 1

[[nodiscard]] DllExports create_riched20_thunks(bool guest_is_64bit, RichEditModuleServices services);
[[nodiscard]] DllExports create_riched32_thunks(RichEditModuleServices services);

} // namespace vitreo::winapi::riched20
