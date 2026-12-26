// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file message_park_audit.hpp
/// @brief VITREO_MISSED_WAKE_AUDIT at the capped parks of GetMessage and
///        MsgWaitForMultipleObjects (winapi/system/ntdll/sync/missed_wake_audit.hpp).

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/sync/missed_wake_audit.hpp"

namespace vitreo::windowing {
class HwndManager;
class MessageQueue;
}

namespace vitreo::winapi::inline user32 {

class PaintingManager;
class User32ExtManager;

/// The missed-wake sources a MsgWait with @p wake_mask (QS_*) waits for:
/// its message classes, and its handles.
[[nodiscard]] u32 missed_wake_sources_for_mask(u32 wake_mask) noexcept;

/// One per wait. before_park() records the sources ready before a park the
/// cap bounds; after_park() reports those that became ready during a park
/// that then ran the whole cap without being woken.
class MessageParkAudit {
public:
    struct Sources {
        windowing::MessageQueue& queue;
        const windowing::HwndManager& hwnd_mgr;
        PaintingManager* paint = nullptr;
        User32ExtManager* ext = nullptr;
    };

    MessageParkAudit(const char* site, u32 cap_ms, const Sources& sources,
                     u32 tid, u32 relevant) noexcept
        : m_timer(cap_ms), m_site(site), m_sources(sources), m_tid(tid),
          m_relevant(relevant) {}

    void before_park(u32 park_ms) {
        if (m_timer.begin(park_ms)) [[unlikely]] snapshot();
    }
    /// @p handle_ready: the readiness check after the park acquired one of
    /// the waited handles.
    void after_park(bool handle_ready = false) {
        if (m_timer.end()) [[unlikely]] report(handle_ready);
    }

private:
    [[nodiscard]] u32 ready_sources() const;
    void snapshot();
    void report(bool handle_ready);

    CappedParkTimer m_timer;
    const char* m_site;
    Sources m_sources;
    u32 m_tid;
    u32 m_relevant;
    u32 m_ready_before{0};
    u32 m_timer_due_ms{0};
    u64 m_generation{0};
};

} // namespace vitreo::winapi::user32
