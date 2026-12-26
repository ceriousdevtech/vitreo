#pragma once

/// @file mouse_hit_routing.hpp
/// @brief What happens to uncaptured mouse input before GetMessage returns it:
/// WM_NCHITTEST, WM_SETCURSOR, and the WM_NC* form of a non-client hit
/// (https://learn.microsoft.com/en-us/windows/win32/menurc/wm-setcursor,
/// https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-nchittest).
///
/// Measured with real input (tools/oracle_probe/setcursor_probe.c,
/// tests/oracle_data/setcursor_probe{32,64}.expected; x86 and x64 agree), for
/// every move, button-down and button-up:
///  * WM_NCHITTEST goes to the window under the cursor, then WM_SETCURSOR with
///    wParam that window, LOWORD(lParam) the hit code and HIWORD(lParam) the
///    client mouse message (WM_MOUSEMOVE, WM_LBUTTONDOWN, ...) even when the
///    hit is non-client;
///  * HTCLIENT delivers the client message; HTNOWHERE and HTERROR deliver
///    nothing; any other code delivers the WM_NC* message, wParam the hit code
///    and lParam the screen point;
///  * while the mouse is captured neither message is sent and the client
///    message goes to the capture window (the host leaves cursor_hwnd unset).
/// HTTRANSPARENT (tools/oracle_probe/ncinput_probe.c "tr-" cases): no
/// WM_SETCURSOR; the window beneath in the same thread is hit-tested next
/// (sibling, then parent, then the top-level window beneath), and gets the
/// whole sequence, lParam in its client coordinates. Other threads' windows
/// never get it (Learn: "underlying windows in the same thread"); with no
/// window left, nothing is delivered.

#include <vitreo/common.hpp>
#include "windowing/messages/message_types.hpp"
#include "winapi/user32/windows/nc_hit_test.hpp"

namespace vitreo::winapi::inline user32 {
namespace mouse_hit_routing {

/// The WM_NC* message for a client mouse message, or 0 for one without a
/// non-client form (the wheels). WM_NCMOUSEMOVE..WM_NCMBUTTONDBLCLK and
/// WM_NCXBUTTONDOWN..WM_NCXBUTTONDBLCLK mirror WM_MOUSEMOVE..WM_MBUTTONDBLCLK
/// and WM_XBUTTONDOWN..WM_XBUTTONDBLCLK.
[[nodiscard]] constexpr u32 nonclient_message(u32 client) noexcept {
    constexpr u32 kMouseMove = 0x0200, kMButtonDblClk = 0x0209, kNcMouseMove = 0x00A0;
    constexpr u32 kXButtonDown = 0x020B, kXButtonDblClk = 0x020D, kNcXButtonDown = 0x00AB;
    if (client >= kMouseMove && client <= kMButtonDblClk) return client - kMouseMove + kNcMouseMove;
    if (client >= kXButtonDown && client <= kXButtonDblClk) {
        return client - kXButtonDown + kNcXButtonDown;
    }
    return 0;
}

enum class Routed {
    Unrouted,     ///< not uncaptured host mouse input; unchanged
    Client,       ///< HTCLIENT: the client message, unchanged
    NonClient,    ///< rewritten to its WM_NC* form
    Dropped,      ///< HTNOWHERE / HTERROR: not delivered
    Transparent,  ///< HTTRANSPARENT: the window beneath should get it
};

/// Hit-test @p msg at @p screen and, when @p send_cursor, send WM_SETCURSOR.
/// @p send is (hwnd, message, wParam, lParam) -> LRESULT, run on the thread
/// that owns msg.hwnd.
template <class Send>
[[nodiscard]] Routed route(windowing::MSG& msg, windowing::Point screen, bool send_cursor,
                           Send&& send) {
    const u32 nonclient = nonclient_message(msg.message);
    if (msg.cursor_hwnd == windowing::NULL_HWND || nonclient == 0) return Routed::Unrouted;
    const u64 point = (static_cast<u64>(static_cast<u16>(screen.y)) << 16) |
                      static_cast<u16>(screen.x);
    const i32 hit = static_cast<i32>(send(msg.hwnd, windowing::WM::NCHITTEST, 0, point));
    if (hit == static_cast<i32>(HT::TRANSPARENT)) {
        msg.cursor_hwnd = windowing::NULL_HWND;
        return Routed::Transparent;
    }
    if (send_cursor) {
        const u64 lparam = (static_cast<u64>(msg.message & 0xFFFFu) << 16) |
                           static_cast<u16>(hit);
        (void)send(msg.hwnd, windowing::WM::SETCURSOR, static_cast<u64>(msg.cursor_hwnd),
                   lparam);
    }
    msg.cursor_hwnd = windowing::NULL_HWND;
    if (hit == static_cast<i32>(HT::CLIENT)) return Routed::Client;
    if (hit == static_cast<i32>(HT::NOWHERE) || hit == static_cast<i32>(HT::ERROR_VAL)) {
        return Routed::Dropped;
    }
    msg.message = nonclient;
    msg.wParam = static_cast<u64>(static_cast<u32>(hit));
    msg.lParam = point;
    msg.pt = screen;
    return Routed::NonClient;
}

} // namespace mouse_hit_routing
} // namespace vitreo::winapi::user32
