// SPDX-License-Identifier: LGPL-2.1-only

/// @file post_message.cpp
/// @brief PostMessage and SendNotifyMessage: asynchronous message delivery.
///
/// MessageSendManager::post_message and send_notify_message, and the table of
/// messages Windows refuses to deliver asynchronously (post_message_policy.inc)
/// with the error each refusal sets.

#include "winapi/user32/user32_switches.hpp"
#include "message_send.hpp"
#include "winapi/user32/messages/message_time.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "ipc/hwnd_registry.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include <atomic>
#include <unistd.h>
#include <cstdlib>
#include <string>
#include <cstdio>
#include <vector>

#include <algorithm>
#include <iterator>

namespace vitreo::winapi::inline user32 {

namespace {
struct AsyncRefusal {
    u32 message;
    u32 error;
};
constexpr AsyncRefusal kAsyncRefusals[] = {
#include "post_message_policy.inc"
};
} // namespace

u32 MessageSendManager::async_message_refusal(u32 msg) noexcept {
    const auto* end = std::end(kAsyncRefusals);
    const auto* it = std::lower_bound(
        std::begin(kAsyncRefusals), end, msg,
        [](const AsyncRefusal& row, u32 value) { return row.message < value; });
    return (it != end && it->message == msg) ? it->error : 0u;
}

bool MessageSendManager::send_notify_message(windowing::HWND hwnd, u32 msg,
                                             u64 wParam, u64 lParam) {
    // s2msg_queue_probe: an invalid window fails first (send_notify_invalid,
    // 1400), then the synchronous-only refusal -- even when the window is the
    // caller's own (sendnotify_settext_same_thread, 1159).
    if (hwnd != windowing::HWND_BROADCAST &&
        (hwnd == windowing::NULL_HWND || !m_hwnd_mgr.is_valid(hwnd))) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        return false;
    }
    if (const u32 refusal = async_message_refusal(msg)) {
        set_last_error(refusal);
        return false;
    }
    const u32 sender = ThreadManager::get_current_thread_id_static();
    const auto deliver = [&](windowing::HWND target) {
        const auto owner = m_hwnd_mgr.owner_thread_id(target);
        if (!owner || *owner == sender) {
            (void)send_message(target, msg, wParam, lParam);
            return;
        }
        (void)m_queue.notify_thread_send(sender, *owner,
            [this, target, msg, wParam, lParam] {
                return send_message(target, msg, wParam, lParam);
            });
    };
    if (hwnd == windowing::HWND_BROADCAST) {
        for (const auto target : m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
            deliver(target);
        }
        return true;
    }
    deliver(hwnd);
    return true;
}

bool MessageSendManager::send_message_callback(windowing::HWND hwnd, u32 msg, u64 wParam,
                                               u64 lParam, GuestAddr callback, u64 data,
                                               bool is64) {
    // wine_staples_batch2_probe "-- SendMessageCallbackW" (x86 = x64): an
    // invalid window is ERROR_INVALID_WINDOW_HANDLE, then the
    // synchronous-only refusal (WM_SETTEXT, WM_GETTEXTLENGTH: 1159) even for
    // the caller's own window; same thread: the window procedure, then the
    // callback, before the call returns; another thread: the callback runs
    // when the caller pumps its queue; the last error is left alone.
    if (hwnd != windowing::HWND_BROADCAST &&
        (hwnd == windowing::NULL_HWND || !m_hwnd_mgr.is_valid(hwnd))) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        return false;
    }
    if (const u32 refusal = async_message_refusal(msg)) {
        set_last_error(refusal);
        return false;
    }
    const u32 sender = ThreadManager::get_current_thread_id_static();
    const auto call_back = [this, callback, msg, data, is64](windowing::HWND target, u64 result) {
        if (callback == 0 || !m_guest_call) return;
        const u64 args[4] = {static_cast<u64>(target), msg, data, result};
        (void)m_guest_call(callback, args, 4, is64);
    };
    const auto deliver = [&](windowing::HWND target) {
        const auto owner = m_hwnd_mgr.owner_thread_id(target);
        if (!owner || *owner == sender) {
            call_back(target, send_message(target, msg, wParam, lParam));
            return;
        }
        (void)m_queue.notify_thread_send(sender, *owner,
            [this, target, msg, wParam, lParam, sender, call_back] {
                const u64 result = send_message(target, msg, wParam, lParam);
                (void)m_queue.post_thread_task(sender, [call_back, target, result] {
                    call_back(target, result);
                });
                return result;
            });
    };
    if (hwnd == windowing::HWND_BROADCAST) {
        for (const auto target : m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
            deliver(target);
        }
        return true;
    }
    deliver(hwnd);
    return true;
}

i32 MessageSendManager::broadcast_system_message(u32 flags, std::optional<u32>& info, u32 msg,
                                                 u64 wParam, u64 lParam) {
    // Learn BroadcastSystemMessage(Ex) / winuser.h BSF_* and BSM_*; measured
    // by wine_staples_batch2_probe "-- BroadcastSystemMessageW":
    //  * flags outside BSF_QUERY .. BSF_SENDNOTIFYMESSAGE (BSF_LUID and
    //    BSF_RETURNHDESK belong to the Ex form) and BSM_* bits outside 0x1F
    //    are 0 / ERROR_INVALID_PARAMETER;
    //  * BSF_QUERY with BSF_POSTMESSAGE (or BSF_SENDNOTIFYMESSAGE) is 0 with
    //    the last error untouched;
    //  * a NULL lpInfo or BSM_ALLCOMPONENTS reaches everything and reports
    //    0x0F; BSM_ALLDESKTOPS needs SE_TCB_NAME and is dropped without it;
    //    a request that names no applications is -1 (nothing receives it);
    //  * BSF_IGNORECURRENTTASK skips the calling thread's windows.
    // Only applications receive broadcasts: Windows no longer sends them to
    // drivers either. Recipients are the top-level windows of this process
    // and, for posted and notify broadcasts, of every peer guest process.
    constexpr u32 BSF_QUERY = 0x1, BSF_IGNORECURRENTTASK = 0x2, BSF_POSTMESSAGE = 0x10,
                  BSF_SENDNOTIFYMESSAGE = 0x100, kValidFlags = 0x1FF;
    constexpr u32 BSM_ALLCOMPONENTS = 0, BSM_APPLICATIONS = 0x8, BSM_ALLDESKTOPS = 0x10,
                  kValidRecipients = 0x1F, kEveryComponent = 0x0F;
    constexpr u64 BROADCAST_QUERY_DENY = 0x424D5144;
    if ((flags & ~kValidFlags) != 0 || (info && (*info & ~kValidRecipients) != 0)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    if ((flags & BSF_QUERY) != 0 && (flags & (BSF_POSTMESSAGE | BSF_SENDNOTIFYMESSAGE)) != 0) {
        return 0;
    }
    u32 recipients = info ? *info : BSM_ALLCOMPONENTS;
    if (recipients == BSM_ALLCOMPONENTS) recipients = kEveryComponent;
    recipients &= ~BSM_ALLDESKTOPS;  // SE_TCB_NAME is not held by a guest
    if ((recipients & BSM_APPLICATIONS) == 0) return -1;
    if (info) *info = recipients;
    const u32 sender = ThreadManager::get_current_thread_id_static();
    std::vector<windowing::HWND> targets;
    for (const auto target : m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
        const auto owner = m_hwnd_mgr.owner_thread_id(target);
        if ((flags & BSF_IGNORECURRENTTASK) != 0 && owner && *owner == sender) continue;
        targets.push_back(target);
    }
    const bool async = (flags & (BSF_POSTMESSAGE | BSF_SENDNOTIFYMESSAGE)) != 0;
    if (async) {
        // A message whose parameters need marshalling cannot be posted; it
        // reaches nobody and the call still reports success (measured
        // settext_post).
        if (async_message_refusal(msg) != 0) return 1;
        for (const auto target : targets) {
            if ((flags & BSF_POSTMESSAGE) != 0) (void)post_message(target, msg, wParam, lParam);
            else (void)send_notify_message(target, msg, wParam, lParam);
        }
        const auto cursor = posted_message_cursor();
        const ipc::PostedMessagePoint peer_cursor{cursor.x, cursor.y};
        for (const auto& entry : ipc::hwnd_registry_enumerate()) {
            if (entry.parent_hwnd != 0 || entry.owner_host_pid == static_cast<u32>(::getpid())) continue;
            (void)ipc::remote_post_message(static_cast<pid_t>(entry.owner_host_pid), entry.hwnd, msg,
                                           wParam, lParam, peer_cursor);
        }
        return 1;
    }
    for (const auto& entry : ipc::hwnd_registry_enumerate()) {
        if (entry.parent_hwnd == 0 && entry.owner_host_pid != static_cast<u32>(::getpid())) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!BroadcastSystemMessage: "
                                     "synchronous broadcast to other guest processes' windows\n");
            }
            break;
        }
    }
    for (const auto target : targets) {
        if (!m_hwnd_mgr.is_valid(target)) continue;
        const u64 result = send_message(target, msg, wParam, lParam);
        // BSF_QUERY: the next recipient only when this one returned TRUE.
        if ((flags & BSF_QUERY) != 0 && (result == BROADCAST_QUERY_DENY || result == 0)) return 0;
    }
    return 1;
}

// -----------------------------------------------------------------------------
// post_message
// -----------------------------------------------------------------------------

bool MessageSendManager::post_message(
    windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam
) {
    return post_message(hwnd, msg, wParam, lParam, posted_message_cursor());
}

bool MessageSendManager::post_message(
    windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, windowing::Point cursor
) {
    // Build the MSG. Always record target_thread_id so belongs_to_thread can
    // still attribute the message if the HWND is later destroyed (Windows keeps
    // posted messages on the creating thread's queue until retrieved).
    auto build_msg = [&](windowing::HWND target) -> windowing::MSG {
        windowing::MSG queued{target, msg, wParam, lParam, tick_count32(), cursor};
        if (target == windowing::NULL_HWND) {
            queued.target_thread_id =
                ThreadManager::get_current_thread_id_static();
        } else if (const auto owner = m_hwnd_mgr.owner_thread_id(target)) {
            queued.target_thread_id = *owner;
        } else {
            queued.target_thread_id =
                ThreadManager::get_current_thread_id_static();
        }
        return queued;
    };

    const bool diag = switches::user32::postmsg_diag.enabled();
    const u32 tid = ThreadManager::get_current_thread_id_static();

    // HWND_BROADCAST: post to all top-level windows
    if (hwnd == windowing::HWND_BROADCAST) {
        auto children = m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP);
        for (auto child : children) {
            m_queue.post(build_msg(child));
        }
        if (diag) {
            std::fprintf(stderr,
                         "[postmsg-diag] tid=%u HWND_BROADCAST msg=0x%x "
                         "wParam=0x%llx lParam=0x%llx targets=%zu\n",
                         tid, msg,
                         static_cast<unsigned long long>(wParam),
                         static_cast<unsigned long long>(lParam),
                         children.size());
            std::fflush(stderr);
        }
        return true;
    }

    // NULL HWND: thread message
    if (hwnd == windowing::NULL_HWND) {
        m_queue.post(build_msg(windowing::NULL_HWND));
        if (diag) {
            std::fprintf(stderr,
                         "[postmsg-diag] tid=%u HWND_NULL msg=0x%x "
                         "wParam=0x%llx lParam=0x%llx\n",
                         tid, msg,
                         static_cast<unsigned long long>(wParam),
                         static_cast<unsigned long long>(lParam));
            std::fflush(stderr);
        }
        return true;
    }

    // Normal window: validate HWND exists
    if (!m_hwnd_mgr.is_valid(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        if (diag) {
            std::fprintf(stderr,
                         "[postmsg-diag] tid=%u INVALID hwnd=0x%x msg=0x%x\n",
                         tid, hwnd, msg);
            std::fflush(stderr);
        }
        return false;
    }

    const windowing::MSG queued = build_msg(hwnd);
    m_queue.post(queued);
    if (diag) {
        const auto owner = m_hwnd_mgr.owner_thread_id(hwnd);
        std::fprintf(stderr,
                     "[postmsg-diag] tid=%u hwnd=0x%x owner_tid=%u "
                     "target_tid=%u msg=0x%x wParam=0x%llx lParam=0x%llx\n",
                     tid, hwnd, owner.value_or(0), queued.target_thread_id, msg,
                     static_cast<unsigned long long>(wParam),
                     static_cast<unsigned long long>(lParam));
        std::fflush(stderr);
    }
    return true;
}

} // namespace vitreo::winapi::user32
