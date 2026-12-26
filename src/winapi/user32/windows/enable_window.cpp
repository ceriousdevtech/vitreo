#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/messages/message_send.hpp"

namespace vitreo::winapi::inline user32 {

bool ShowWindowManager::enable_window(windowing::HWND hwnd, bool enable) {
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return false;

    const bool previously_enabled = win->enabled;
    win->enabled = enable;
    (void)m_control_host.set_control_enabled(hwnd, enable);

    // Learn EnableWindow: "If the window is being disabled or enabled, the
    // system sends a WM_ENABLE message" -- to a control whose procedure is a
    // class procedure too (a self-drawn check box repaints on it).
    if (enable != previously_enabled && m_msgsend_mgr != nullptr) {
        (void)m_msgsend_mgr->send_message(hwnd, windowing::WM::ENABLE, enable ? 1u : 0u, 0);
    } else if (enable != previously_enabled && win->wndproc != 0) {
        send_or_post(hwnd, win->wndproc, windowing::WM::ENABLE,
                     enable ? 1u : 0u, 0);
    }
    return previously_enabled;
}

} // namespace vitreo::winapi::user32
