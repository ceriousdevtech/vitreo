#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "windowing/resources/resource_walker.hpp"
/// @file message_send.cpp
/// @brief PostQuitMessage/PostMessageW/SendMessageW implementation (WIN32-055)
///
/// MessageSendManager core, the post-side thunks and the export table. The
/// SendMessage thunks live in send_message_thunks.cpp, the cross-process and
/// timeout paths in send_message_peer.cpp / send_message_timeout.cpp, and the
/// native-control handlers in control_*.cpp.

#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/messages/ansi_char_message.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/model/diag_flags.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/user32/messages/cross_process_send.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include <unistd.h>
#include <algorithm>
#include <pthread.h>
#include <cstdlib>
#include <optional>
#include <string>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline user32 {

// wstring_to_utf8 now lives in user32_ext.cpp and is declared in
// user32_internal.hpp. The copy that stood here was identical; two
// encoders that disagree on an edge case produce text that differs by
// path, which is why it is shared rather than re-derived.

// =============================================================================
// MessageSendManager
// =============================================================================

// Progress/button/font message codes: message_send.hpp

MessageSendManager::MessageSendManager(
    windowing::HwndManager& hwnd_mgr,
    windowing::MessageQueue& queue,
    windowing::CocoaBridge& bridge
)
    : m_hwnd_mgr{hwnd_mgr}
    , m_queue{queue}
    , m_bridge{bridge}
    , m_wndproc_callback{}
{}

void MessageSendManager::set_wndproc_callback(SendWndProcCallback callback) {
    m_wndproc_callback = std::move(callback);
}

u64 MessageSendManager::wndproc_for(windowing::HWND hwnd) const {
    const auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return 0;
    return win->wndproc;
}

void MessageSendManager::set_common_controls_v6(bool v6) {
    m_common_controls_v6 = v6;
    m_bridge.set_command_links_self_drawn(v6);
}

bool MessageSendManager::command_link_extras(windowing::HWND hwnd, std::u16string& note, bool& shield) const {
    std::lock_guard lock(m_control_state_mutex);
    const auto it = m_button_ext_state.find(hwnd);
    if (it == m_button_ext_state.end()) return false;
    note = it->second.note;
    shield = it->second.shield;
    return true;
}

bool MessageSendManager::set_control_text(windowing::HWND hwnd, const std::wstring& text) {
    invalidate_check_button(hwnd);
    // The STATIC class repaints on WM_SETTEXT; an SS_OWNERDRAW one does it
    // through WM_DRAWITEM to its parent (measured,
    // ownerdraw_static_repaint_probe "settext: drawitem=1").
    if (m_paint_mgr != nullptr) {
        if (const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
            win != nullptr && (win->style & 0x1Fu) == 0x0Du && [&] {
                const std::wstring_view cls = win->control_class_name();
                if (cls.size() != 6) return false;
                for (usize i = 0; i < 6; ++i) {
                    wchar_t c = cls[i];
                    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
                    if (c != L"static"[i]) return false;
                }
                return true;
            }()) {
            // ... at once: right after SetWindowText the static has no
            // update region left (trackbar_ticks_redraw_probe
            // "static_settext pending=0"), as UpdateWindow does.
            (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
            if (m_paint_mgr->needs_paint(static_cast<u64>(hwnd))) (void)send_message(hwnd, 0x000F, 0, 0);
        }
    }
    return m_bridge.set_control_text(hwnd, text);
}

bool MessageSendManager::is_self_drawn_check_button(windowing::HWND hwnd) const {
    // BS_CHECKBOX, BS_AUTOCHECKBOX, BS_RADIOBUTTON, BS_3STATE, BS_AUTO3STATE,
    // BS_AUTORADIOBUTTON without BS_PUSHLIKE: drawn by the Button class
    // procedure with GDI (User32ExtManager::paint_check_button).
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return false;  // subclassed or not: the class procedure paints it
    const std::wstring_view cls = win->control_class_name();
    if (cls.size() != 6) return false;
    for (usize i = 0; i < 6; ++i) {
        wchar_t c = cls[i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != L"button"[i]) return false;
    }
    const u32 type = win->style & 0xF;
    // comctl32 v6 command links (BS_COMMANDLINK / BS_DEFCOMMANDLINK) are
    // drawn by the class procedure too (User32ExtManager::paint_command_link).
    if (m_common_controls_v6 && (type == 0xE || type == 0xF)) return true;
    return (type == 0x2 || type == 0x3 || type == 0x4 || type == 0x5 || type == 0x6 || type == 0x9) &&
           (win->style & 0x1000) == 0;
}

void MessageSendManager::invalidate_check_button(windowing::HWND hwnd) {
    if (m_paint_mgr && is_self_drawn_check_button(hwnd)) {
        (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
    }
}

std::wstring MessageSendManager::get_control_text(windowing::HWND hwnd) const {
    return m_bridge.get_control_text(hwnd);
}

windowing::WindowData* MessageSendManager::window_data(windowing::HWND hwnd) {
    return m_hwnd_mgr.find(hwnd);
}


// -----------------------------------------------------------------------------
// post_quit_message
// -----------------------------------------------------------------------------

void MessageSendManager::post_quit_message(int exit_code) {
    m_queue.post_quit(exit_code, ThreadManager::get_current_thread_id_static());
}


// -----------------------------------------------------------------------------
// post_thread_message
// -----------------------------------------------------------------------------

bool MessageSendManager::thread_accepts_messages(u32 thread_id) const {
    if (thread_id == 0) return false;
    const auto owner = ipc::primary_thread_owner(thread_id);
    if (owner && *owner != static_cast<u32>(::getpid()) &&
        ipc::remote_process_endpoint_available(static_cast<pid_t>(*owner))) {
        return true;
    }
    return !m_thread_alive || m_thread_alive(thread_id);
}

windowing::Point MessageSendManager::posted_message_cursor() const {
    windowing::Point point;
    m_bridge.get_native_cursor_pos(point.x, point.y);
    return point;
}

bool MessageSendManager::post_thread_message(
    u32 thread_id, u32 msg, u64 wParam, u64 lParam
) {
    const auto point = posted_message_cursor();
    // A Windows thread ID is not a host process ID. Resolve the published
    // primary identity before contacting its owning USER32 endpoint.
    const auto owner = ipc::primary_thread_owner(thread_id);
    if (owner && *owner != static_cast<u32>(::getpid()) &&
        ipc::remote_process_endpoint_available(static_cast<pid_t>(*owner))) {
        const bool posted = ipc::remote_post_thread_message(
            static_cast<pid_t>(*owner), msg, wParam, lParam, ipc::PostedMessagePoint{point.x, point.y});
        ipc::ipc_log(
            "PostThreadMessage remote tid=%u msg=0x%x wParam=0x%llx "
            "lParam=0x%llx result=%d",
            thread_id, msg, static_cast<unsigned long long>(wParam),
            static_cast<unsigned long long>(lParam), posted ? 1 : 0);
        VITREO_TRACE(
            "[send] PostThreadMessageW remote tid=%u msg=0x%x -> %d\n",
            thread_id, msg, posted ? 1 : 0);
        return posted;
    }

    windowing::MSG m{windowing::NULL_HWND, msg, wParam, lParam, 0, point};
    m.target_thread_id = thread_id;
    m_queue.post(m);
    VITREO_TRACE( "[send] PostThreadMessageW tid=%u msg=0x%x wParam=0x%llx lParam=0x%llx\n",
                 thread_id, msg, static_cast<unsigned long long>(wParam),
                 static_cast<unsigned long long>(lParam));
    return true;
}

// =============================================================================
// Thunk Implementations
// =============================================================================

void impl_PostQuitMessage(Marshaler& m, MessageSendManager& msm) {
    u32 tid = winapi::ThreadManager::get_current_thread_id_static();
    int exitCode = static_cast<int>(m.arg(0));
    if (message_send_diag_logs_enabled()) {
        std::fprintf(stderr, "[btn-diag] PostQuitMessage(exitCode=%d) tid=%u\n",
                    exitCode, tid);
    }
    // Win32 posts WM_QUIT to the calling thread's queue, including GUI worker
    // threads. MessageQueue keeps quit state per guest thread.
    msm.post_quit_message(exitCode);
}

static void post_message_common(Marshaler& m, MessageSendManager& msm,
                                bool ansi) {
    auto hwnd   = static_cast<windowing::HWND>(m.arg(0));
    auto msg    = static_cast<u32>(m.arg(1));
    auto wParam = m.arg(2);
    auto lParam = m.arg(3);
    // PostMessageA queues a character message in its Unicode form
    // (s2msg_ansi_msg_probe posta_getw_*).
    if (ansi && ansi_char_message::is_char_message(msg)) {
        wParam = ansi_char_message::to_unicode(wParam);
    }
    // s2msg_queue_probe: an invalid window fails with
    // ERROR_INVALID_WINDOW_HANDLE before the message is examined
    // (post_invalid_hwnd_settext); then synchronous-only messages fail
    // (post_settext_ptr / post_broadcast_settext: ERROR_MESSAGE_SYNC_ONLY).
    // A window another capsule process owns is valid too (Learn: an HWND is
    // system-wide); its message goes to that process's queue.
    u32 peer_owner = 0;
    if (hwnd != windowing::NULL_HWND && hwnd != windowing::HWND_BROADCAST &&
        msm.window_data(hwnd) == nullptr) {
        peer_owner = peer_owner_of(hwnd);
        if (peer_owner == 0) {
            set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
            m.set_return(0u);
            return;
        }
    }
    if (const u32 refusal = MessageSendManager::async_message_refusal(msg)) {
        set_last_error(refusal);
        m.set_return(0u);
        return;
    }
    const auto cursor = msm.posted_message_cursor();
    const ipc::PostedMessagePoint peer_cursor{cursor.x, cursor.y};
    if (peer_owner != 0) {
        // Posted values cross unmarshaled, as on Windows: every message whose
        // parameters are pointers is synchronous-only and was refused above.
        if (!ipc::remote_post_message(static_cast<pid_t>(peer_owner), hwnd, msg,
                                      wParam, lParam, peer_cursor)) {
            set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
            m.set_return(0u);
            return;
        }
        m.set_return(1u);
        return;
    }
    bool result = msm.post_message(hwnd, msg, wParam, lParam, cursor);
    if (result && hwnd == windowing::HWND_BROADCAST) {
        // Learn PostMessage: HWND_BROADCAST posts to every top-level window
        // in the system -- the peers' too.
        for (const auto& entry : ipc::hwnd_registry_enumerate()) {
            if (entry.parent_hwnd != 0 ||
                entry.owner_host_pid == static_cast<u32>(::getpid())) {
                continue;
            }
            (void)ipc::remote_post_message(static_cast<pid_t>(entry.owner_host_pid),
                                           entry.hwnd, msg, wParam, lParam, peer_cursor);
        }
    }
    m.set_return(result ? 1u : 0u);
}

void impl_PostMessageW(Marshaler& m, MessageSendManager& msm) {
    post_message_common(m, msm, /*ansi=*/false);
}

static void post_thread_message_common(Marshaler& m, MessageSendManager& msm,
                                       bool ansi) {
    auto thread_id = static_cast<u32>(m.arg(0));
    auto msg       = static_cast<u32>(m.arg(1));
    auto wParam    = m.arg(2);
    auto lParam    = m.arg(3);
    // s2msg_ansi_msg_probe postthreada_getw_char_80: the A form queues the
    // Unicode character.
    if (ansi && ansi_char_message::is_char_message(msg)) {
        wParam = ansi_char_message::to_unicode(wParam);
    }
    // Thread first (post_thread_bogus / post_thread_zero:
    // ERROR_INVALID_THREAD_ID), then the synchronous-only refusal
    // (post_thread_settext).
    if (!msm.thread_accepts_messages(thread_id)) {
        set_last_error(error_codes::ERROR_INVALID_THREAD_ID);
        m.set_return(0u);
        return;
    }
    if (const u32 refusal = MessageSendManager::async_message_refusal(msg)) {
        set_last_error(refusal);
        m.set_return(0u);
        return;
    }
    bool result = msm.post_thread_message(thread_id, msg, wParam, lParam);
    m.set_return(result ? 1u : 0u);
}

void impl_PostThreadMessageW(Marshaler& m, MessageSendManager& msm) {
    post_thread_message_common(m, msm, /*ansi=*/false);
}

void impl_SendNotifyMessageW(Marshaler& m, MessageSendManager& msm) {
    // BOOL SendNotifyMessage(HWND, UINT, WPARAM, LPARAM). The messages it
    // accepts carry no pointers, so A and W deliver the same payload.
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const auto msg = static_cast<u32>(m.arg(1));
    m.set_return(msm.send_notify_message(hwnd, msg, m.arg(2), m.arg(3)) ? 1u : 0u);
}

// BOOL SendMessageCallback(HWND, UINT, WPARAM, LPARAM, SENDASYNCPROC,
// ULONG_PTR). The messages it accepts carry no pointers; the A form sends
// character messages in their Unicode form, as PostMessageA queues them.
template <bool Ansi>
void impl_SendMessageCallback(Marshaler& m, MessageSendManager& msm) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const auto msg = static_cast<u32>(m.arg(1));
    u64 wParam = m.arg(2);
    if (Ansi && ansi_char_message::is_char_message(msg)) wParam = ansi_char_message::to_unicode(wParam);
    m.set_return(msm.send_message_callback(hwnd, msg, wParam, m.arg(3), m.arg_ptr(4), m.arg(5),
                                           m.cpu_is_64bit()) ? 1u : 0u);
}

// long BroadcastSystemMessage(DWORD flags, LPDWORD lpInfo, UINT Msg,
// WPARAM, LPARAM) (post_message.cpp: broadcast_system_message).
template <bool Ansi>
void impl_BroadcastSystemMessage(Marshaler& m, MessageSendManager& msm) {
    const u32 flags = m.arg32(0);
    const GuestAddr info_ptr = m.arg_ptr(1);
    const auto msg = static_cast<u32>(m.arg(2));
    u64 wParam = m.arg(3);
    if (Ansi && ansi_char_message::is_char_message(msg)) wParam = ansi_char_message::to_unicode(wParam);
    std::optional<u32> info;
    if (info_ptr != 0) info = m.read_u32(info_ptr).value_or(0);
    const i32 result = msm.broadcast_system_message(flags, info, msg, wParam, m.arg(4));
    if (info_ptr != 0 && info) (void)m.write_u32(info_ptr, *info);
    m.set_return(static_cast<u32>(result));
}

// =============================================================================
// ANSI (A-suffix) Wrappers
// =============================================================================

void impl_PostMessageA(Marshaler& m, MessageSendManager& msm) {
    post_message_common(m, msm, /*ansi=*/true);
}

// =============================================================================
// Export Registration
// =============================================================================

// PostThreadMessageA queues character messages in their Unicode form,
// like PostMessageA. The A export is 4 arguments, stdcall 16 bytes.
// A missing-export stub returns 0xFFFFFFFF and pops no bytes, which
// imbalances the caller.
static void user32_PostThreadMessageA(Marshaler& m, MessageSendManager& msm) {
    post_thread_message_common(m, msm, true);
}

// BOOL InSendMessage(void) / DWORD InSendMessageEx(LPVOID lpReserved) /
// BOOL ReplyMessage(LRESULT) (Learn; s2msg_queue_probe same_thread,
// cross mode=0..2: ISMEX_SEND 1, ISMEX_NOTIFY 2, | ISMEX_REPLIED 8).
// Only a message sent by ANOTHER thread counts; the thread's own
// SendMessage calls its window procedure directly.
static void user32_InSendMessage(Marshaler& m) {
    m.set_return(windowing::MessageQueue::current_send_flags() != 0 ? 1u : 0u);
}

static void user32_InSendMessageEx(Marshaler& m) {
    (void)m.arg_ptr(0); // lpReserved: must be NULL, not examined
    m.set_return(windowing::MessageQueue::current_send_flags());
}

static void user32_ReplyMessage(Marshaler& m) {
    // Not processing a cross-thread send: FALSE, last error untouched
    // (reply_not_in_send).
    m.set_return(windowing::MessageQueue::reply_message(m.arg(0)) ? 1u : 0u);
}

// BOOL GetInputState(void): nonzero when the calling thread's queue holds
// NEW mouse-button or keyboard input (Learn). A PostMessage(WM_KEYDOWN) is
// posted, not input (input_state_posted_keydown = 0).
static void user32_GetInputState(Marshaler& m, MessageSendManager& msm) {
    m.set_return(msm.thread_has_new_input(
        ThreadManager::get_current_thread_id_static(),
        windowing::QS::KEY | windowing::QS::MOUSEBUTTON) ? 1u : 0u);
}

namespace {
constexpr ExportRow<MessageSendManager> kMessageSendExports[] = {
    row<MessageSendManager, impl_PostQuitMessage>("PostQuitMessage", 1, 4),
    row<MessageSendManager, impl_PostMessageW>("PostMessageW", 2, 16),
    row<MessageSendManager, impl_PostMessageA>("PostMessageA", 0, 16),
    // impl_PostThreadMessageW is post_thread_message_common(m, msm, false).
    row<MessageSendManager, impl_PostThreadMessageW>("PostThreadMessageW", 0, 16),
    row<MessageSendManager, user32_PostThreadMessageA>("PostThreadMessageA", 0, 16),
    row<MessageSendManager, impl_SendMessageW>("SendMessageW", 3, 16),
    row<MessageSendManager, impl_SendMessageA>("SendMessageA", 0, 16),
    row<MessageSendManager, impl_SendMessageTimeoutW>("SendMessageTimeoutW", 4, 28),
    row<MessageSendManager, impl_SendMessageTimeoutA>("SendMessageTimeoutA", 0, 28),
    row<MessageSendManager, impl_SendNotifyMessageW>("SendNotifyMessageW", 0, 16),
    row<MessageSendManager, impl_SendNotifyMessageW>("SendNotifyMessageA", 0, 16),
    row<MessageSendManager, user32_InSendMessage>("InSendMessage", 0, 0),
    row<MessageSendManager, user32_InSendMessageEx>("InSendMessageEx", 0, 4),
    row<MessageSendManager, user32_ReplyMessage>("ReplyMessage", 0, 4),
    row<MessageSendManager, user32_GetInputState>("GetInputState", 0, 0),
    row<MessageSendManager, impl_SendMessageCallback<false>>("SendMessageCallbackW", 0, 24),
    row<MessageSendManager, impl_SendMessageCallback<true>>("SendMessageCallbackA", 0, 24),
    row<MessageSendManager, impl_BroadcastSystemMessage<false>>("BroadcastSystemMessageW", 0, 20),
    row<MessageSendManager, impl_BroadcastSystemMessage<true>>("BroadcastSystemMessageA", 0, 20),
    row<MessageSendManager, impl_BroadcastSystemMessage<true>>("BroadcastSystemMessage", 0, 20),
};
}  // namespace

DllExports make_message_send_exports(MessageSendManager& msm) {
    DllExports exports;
    append_rows(exports, kMessageSendExports, msm);
    return exports;
}

} // namespace vitreo::winapi::user32
