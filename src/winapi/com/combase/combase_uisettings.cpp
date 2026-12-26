// SPDX-License-Identifier: LGPL-2.1-only
/// @file combase_uisettings.cpp
/// @brief Windows.UI.ViewManagement.UISettings: IUISettings through IUISettings6
///
/// Contract: windows.ui.viewmanagement.idl (SDK 10.0.26100) for the layouts,
/// tools/oracle_probe/uisettings_probe.c on Windows 11 (x86 and x64, an
/// interactive session) for the behaviour. Every value Win32 also reports is
/// read through the guest's own user32 exports (GetSysColor, GetSystemMetrics,
/// GetCaretBlinkTime, GetDoubleClickTime, SystemParametersInfoW), so UISettings
/// and Win32 cannot disagree. The values only Windows.UI reports are the
/// Windows 11 light-theme defaults the probe measured; Vitreo presents the
/// light theme everywhere (HKCU ...\Themes\Personalize AppsUseLightTheme=1).
/// Nothing here changes while a guest runs, so no event ever fires.

#include "winapi/com/combase/combase.hpp"
#include "winapi/com/combase/combase_internal.hpp"

#include <algorithm>
#include <bit>

namespace vitreo::winapi::inline combase {

namespace {

// SystemParametersInfo actions (WinUser.h).
constexpr u32 SPI_GETMOUSEHOVERTIME = 0x0066;
constexpr u32 SPI_GETCLIENTAREAANIMATION = 0x1042;
constexpr u32 SPI_GETCARETBROWSING = 0x104C;
constexpr u32 SPI_GETCARETWIDTH = 0x2006;
constexpr u32 SPI_GETMESSAGEDURATION = 0x2016;
constexpr u32 SPI_GETHANDEDNESS = 0x2024;

// GetSystemMetrics indices (WinUser.h): x then y of each Size.
constexpr std::array<std::array<u32, 2>, 4> kSizeMetrics = {{
    {13, 14},  // CursorSize: SM_CXCURSOR, SM_CYCURSOR
    {2, 3},    // ScrollBarSize: SM_CXVSCROLL, SM_CYHSCROLL
    {21, 20},  // ScrollBarArrowSize: SM_CXHSCROLL, SM_CYVSCROLL
    {10, 9},   // ScrollBarThumbBoxSize: SM_CXHTHUMB, SM_CYVTHUMB
}};

// UIElementType 0..12 (ActiveCaption .. WindowText) -> COLOR_* index; the
// probe reads exactly GetSysColor of these. Every other value, the
// 1000-1009 range included, is S_OK with a zero (transparent) Color.
constexpr std::array<u32, 13> kElementSysColor = {
    2,   // ActiveCaption       COLOR_ACTIVECAPTION
    1,   // Background          COLOR_BACKGROUND
    15,  // ButtonFace          COLOR_BTNFACE
    18,  // ButtonText          COLOR_BTNTEXT
    9,   // CaptionText         COLOR_CAPTIONTEXT
    17,  // GrayText            COLOR_GRAYTEXT
    13,  // Highlight           COLOR_HIGHLIGHT
    14,  // HighlightText       COLOR_HIGHLIGHTTEXT
    26,  // Hotlight            COLOR_HOTLIGHT
    3,   // InactiveCaption     COLOR_INACTIVECAPTION
    19,  // InactiveCaptionText COLOR_INACTIVECAPTIONTEXT
    5,   // Window              COLOR_WINDOW
    8,   // WindowText          COLOR_WINDOWTEXT
};

/// Windows.UI.Color in memory order: A, R, G, B.
struct UiColor {
    u8 a, r, g, b;
};

// UIColorType 0..8 (Background, Foreground, AccentDark3..AccentLight3) in the
// light theme with the Windows 11 default accent, as measured. Complement (9)
// and anything else is E_INVALIDARG.
constexpr std::array<UiColor, 9> kLightColorValues = {{
    {255, 255, 255, 255},  // Background
    {255, 0, 0, 0},        // Foreground
    {255, 0, 26, 104},     // AccentDark3
    {255, 0, 62, 146},     // AccentDark2
    {255, 0, 103, 192},    // AccentDark1
    {255, 0, 120, 212},    // Accent
    {255, 0, 145, 248},    // AccentLight1
    {255, 76, 194, 255},   // AccentLight2
    {255, 153, 235, 255},  // AccentLight3
}};

[[nodiscard]] VoidResult write_color(Marshaler& m, GuestAddr out, UiColor color) {
    const Byte bytes[4] = {color.a, color.r, color.g, color.b};
    return m.memory().write_bytes(out, bytes, sizeof(bytes));
}

} // namespace

bool CombaseManager::is_uisettings(ObjectType type) {
    switch (type) {
    case ObjectType::UISettings:
    case ObjectType::UISettings2:
    case ObjectType::UISettings3:
    case ObjectType::UISettings4:
    case ObjectType::UISettings5:
    case ObjectType::UISettings6:
        return true;
    default:
        return false;
    }
}

std::unordered_map<GuestAddr, CombaseManager::Object>::iterator
CombaseManager::uisettings_primary(GuestAddr self) {
    auto it = m_objects.find(self);
    if (it == m_objects.end() || !is_uisettings(it->second.type)) return m_objects.end();
    if (it->second.type == ObjectType::UISettings) return it;
    return m_objects.find(it->second.ui_primary);
}

GuestAddr CombaseManager::uisettings_view(GuestAddr primary, u32 version, bool is_64bit) {
    auto it = m_objects.find(primary);
    if (it == m_objects.end() || it->second.type != ObjectType::UISettings) return 0;
    if (version == 1) return primary;
    if (version < 2 || version > 6) return 0;
    GuestAddr& slot = it->second.ui_views[version - 2];
    if (slot != 0 && m_objects.contains(slot)) return slot;
    Object view{};
    view.type = static_cast<ObjectType>(static_cast<u32>(ObjectType::UISettings) + version - 1);
    view.ref_count = 0;  // counted on the object
    view.ui_primary = primary;
    const GuestAddr address = allocate_object(std::move(view), is_64bit);
    // allocate_object may rehash m_objects; look the object up again.
    if (address != 0) m_objects.at(primary).ui_views[version - 2] = address;
    return address;
}

GuestAddr CombaseManager::uisettings_interface(GuestAddr primary, const vitreo::Guid& iid,
                                               bool is_64bit) {
    if (guid_equal(iid, kIID_IUnknown) || guid_equal(iid, IID_IINSPECTABLE) ||
        guid_equal(iid, IID_IAGILEOBJECT) || guid_equal(iid, IID_IUI_SETTINGS)) {
        return uisettings_view(primary, 1, is_64bit);
    }
    const CombaseGuid* versions[] = {&IID_IUI_SETTINGS2, &IID_IUI_SETTINGS3, &IID_IUI_SETTINGS4,
                                     &IID_IUI_SETTINGS5, &IID_IUI_SETTINGS6};
    for (u32 i = 0; i < 5; ++i) {
        if (guid_equal(iid, *versions[i])) return uisettings_view(primary, i + 2, is_64bit);
    }
    return 0;
}

std::unordered_map<GuestAddr, CombaseManager::Object>::iterator
CombaseManager::uisettings_this(Marshaler& m) {
    return uisettings_primary(m.arg_ptr(0));
}

u64 CombaseManager::ui_export(Marshaler& m, const char* dll, const char* name,
                              std::initializer_list<u64> args) {
    return m_export_call ? m_export_call(m, dll, name, args) : 0;
}

u32 CombaseManager::ui_spi_u32(Marshaler& m, u32 action) {
    if (m_ui_scratch == 0) m_ui_scratch = allocate_storage(8, 8);
    if (m_ui_scratch == 0 || m_memory.write_u32(m_ui_scratch, 0).is_err()) return 0;
    if (ui_export(m, "user32.dll", "SystemParametersInfoW", {action, 0, m_ui_scratch, 0}) == 0) {
        return 0;
    }
    return m_memory.read_u32(m_ui_scratch).value_or(0);
}

void CombaseManager::impl_UISettingsGetU32(Marshaler& m, UiU32 property) {
    const GuestAddr out = m.arg_ptr(1);
    if (uisettings_this(m) == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    u32 value = 0;
    switch (property) {
    case UiU32::HandPreference:
        // HandPreference: LeftHanded = 0, RightHanded = 1, the HANDEDNESS
        // values SPI_GETHANDEDNESS reports (both 0 on Windows 11).
        value = ui_spi_u32(m, SPI_GETHANDEDNESS);
        break;
    case UiU32::MessageDuration:
        value = ui_spi_u32(m, SPI_GETMESSAGEDURATION);
        break;
    case UiU32::CaretBlinkRate:
        value = static_cast<u32>(ui_export(m, "user32.dll", "GetCaretBlinkTime", {}));
        break;
    case UiU32::CaretWidth:
        value = ui_spi_u32(m, SPI_GETCARETWIDTH);
        break;
    case UiU32::DoubleClickTime:
        value = static_cast<u32>(ui_export(m, "user32.dll", "GetDoubleClickTime", {}));
        break;
    case UiU32::MouseHoverTime:
        value = ui_spi_u32(m, SPI_GETMOUSEHOVERTIME);
        break;
    }
    m.set_return(m.write_u32(out, value).is_ok() ? S_OK : E_POINTER);
}

void CombaseManager::impl_UISettingsGetSize(Marshaler& m, UiSize property) {
    const GuestAddr out = m.arg_ptr(1);
    if (uisettings_this(m) == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    // Windows.Foundation.Size: Width, Height as FLOAT.
    const auto& metrics = kSizeMetrics[static_cast<u32>(property)];
    const auto metric = [&](u32 index) {
        const i32 pixels = static_cast<i32>(
            static_cast<u32>(ui_export(m, "user32.dll", "GetSystemMetrics", {index})));
        return std::bit_cast<u32>(static_cast<float>(pixels));
    };
    const bool ok = m.write_u32(out, metric(metrics[0])).is_ok() &&
                    m.write_u32(out + 4, metric(metrics[1])).is_ok();
    m.set_return(ok ? S_OK : E_POINTER);
}

void CombaseManager::impl_UISettingsGetBool(Marshaler& m, UiBool property) {
    const GuestAddr out = m.arg_ptr(1);
    if (uisettings_this(m) == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    bool value = false;
    switch (property) {
    case UiBool::AnimationsEnabled:
        value = ui_spi_u32(m, SPI_GETCLIENTAREAANIMATION) != 0;
        break;
    case UiBool::CaretBrowsingEnabled:
        value = ui_spi_u32(m, SPI_GETCARETBROWSING) != 0;
        break;
    case UiBool::AdvancedEffectsEnabled:
        // Transparency effects on (Windows 11 default; the host composites).
        value = true;
        break;
    case UiBool::AutoHideScrollBars:
        // "Always show scrollbars" off (Windows 11 default).
        value = true;
        break;
    }
    m.set_return(m.write_u8(out, value ? 1 : 0).is_ok() ? S_OK : E_POINTER);
}

void CombaseManager::impl_UISettingsUIElementColor(Marshaler& m) {
    const u32 element = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    if (uisettings_this(m) == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    UiColor color{0, 0, 0, 0};
    if (element < kElementSysColor.size()) {
        const u32 colorref = static_cast<u32>(
            ui_export(m, "user32.dll", "GetSysColor", {kElementSysColor[element]}));
        color = {255, static_cast<u8>(colorref & 0xFF), static_cast<u8>((colorref >> 8) & 0xFF),
                 static_cast<u8>((colorref >> 16) & 0xFF)};
    }
    m.set_return(write_color(m, out, color).is_ok() ? S_OK : E_POINTER);
}

void CombaseManager::impl_UISettingsGetTextScaleFactor(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (uisettings_primary(m.arg_ptr(0)) == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    // "Text size" at 100% (HKCU\Software\Microsoft\Accessibility has no
    // TextScaleFactor value).
    m.set_return(m.write_u64(out, std::bit_cast<u64>(1.0)).is_ok() ? S_OK : E_POINTER);
}

void CombaseManager::impl_UISettingsGetColorValue(Marshaler& m) {
    const i32 desired = static_cast<i32>(static_cast<u32>(m.arg(1)));
    const GuestAddr out = m.arg_ptr(2);
    if (uisettings_primary(m.arg_ptr(0)) == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    if (desired < 0 || desired >= static_cast<i32>(kLightColorValues.size())) {
        m.set_return(E_INVALIDARG);
        return;
    }
    m.set_return(write_color(m, out, kLightColorValues[static_cast<usize>(desired)]).is_ok()
                     ? S_OK
                     : E_POINTER);
}

// add_<Event>(TypedEventHandler*, EventRegistrationToken*). uisettings_probe:
// S_OK with a nonzero token and one reference taken on the handler; a NULL
// handler is E_INVALIDARG with the token zeroed, except on IUISettings4,
// which leaves it as it was (@p clear_token_on_error false).
void CombaseManager::impl_UISettingsAddEvent(Marshaler& m, bool clear_token_on_error) {
    const GuestAddr handler = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    auto object = uisettings_primary(m.arg_ptr(0));
    if (object == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    if (handler == 0) {
        if (clear_token_on_error) (void)m.write_u64(out, 0);
        m.set_return(E_INVALIDARG);
        return;
    }
    if (guest_iunknown_ref(m, handler, 1) == 0) {
        (void)m.write_u64(out, 0);
        m.set_return(E_POINTER);
        return;
    }
    // AddRef ran guest code; look the object up again.
    object = uisettings_primary(m.arg_ptr(0));
    if (object == m_objects.end()) {
        (void)guest_iunknown_ref(m, handler, 2);
        m.set_return(E_INVALIDARG);
        return;
    }
    u64 token = object->second.ui_next_token++;
    if (token == 0) token = object->second.ui_next_token++;
    object->second.ui_handlers.emplace_back(token, handler);
    if (m.write_u64(out, token).is_err()) {
        object->second.ui_handlers.pop_back();
        (void)guest_iunknown_ref(m, handler, 2);
        m.set_return(E_POINTER);
        return;
    }
    m.set_return(S_OK);
}

// remove_<Event>(EventRegistrationToken): S_OK whether or not the token is
// registered (uisettings_probe "remove again" / "remove unknown").
void CombaseManager::impl_UISettingsRemoveEvent(Marshaler& m) {
    auto object = uisettings_primary(m.arg_ptr(0));
    if (object == m_objects.end()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const u64 token = m.cpu_is_64bit()
                          ? m.arg(1)
                          : ((m.arg(1) & 0xFFFFFFFFull) | ((m.arg(2) & 0xFFFFFFFFull) << 32));
    auto& handlers = object->second.ui_handlers;
    const auto registration = std::find_if(handlers.begin(), handlers.end(),
                                           [token](const auto& entry) { return entry.first == token; });
    if (registration != handlers.end()) {
        const GuestAddr handler = registration->second;
        handlers.erase(registration);
        (void)guest_iunknown_ref(m, handler, 2);
    }
    m.set_return(S_OK);
}

} // namespace vitreo::winapi::combase
