// SPDX-License-Identifier: LGPL-2.1-only

/// @file message_park_audit.cpp
/// @brief Readiness snapshots for VITREO_MISSED_WAKE_AUDIT at message parks.

#include "message_park_audit.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "windowing/messages/message_queue.hpp"

namespace vitreo::winapi::inline user32 {

u32 missed_wake_sources_for_mask(u32 wake_mask) noexcept {
    u32 sources = missed_wake_bit(MissedWakeSource::WaitedHandle);
    if ((wake_mask & (windowing::QS::POSTMESSAGE | windowing::QS::ALLPOSTMESSAGE)) != 0) {
        sources |= missed_wake_bit(MissedWakeSource::PostedMessage) |
                   missed_wake_bit(MissedWakeSource::NativeAction);
    }
    if ((wake_mask & windowing::QS::SENDMESSAGE) != 0) {
        sources |= missed_wake_bit(MissedWakeSource::SentMessage);
    }
    if ((wake_mask & windowing::QS::INPUT) != 0) {
        sources |= missed_wake_bit(MissedWakeSource::Input);
    }
    if ((wake_mask & windowing::QS::PAINT) != 0) {
        sources |= missed_wake_bit(MissedWakeSource::Paint);
    }
    if ((wake_mask & windowing::QS::TIMER) != 0) {
        sources |= missed_wake_bit(MissedWakeSource::Timer);
    }
    return sources;
}

u32 MessageParkAudit::ready_sources() const {
    bool null_posted = false;
    const u32 qs = m_sources.queue.present_classes(m_tid, m_sources.hwnd_mgr,
                                                   null_posted);
    u32 ready = 0;
    if ((qs & windowing::QS::POSTMESSAGE) != 0) {
        ready |= missed_wake_bit(MissedWakeSource::PostedMessage);
    }
    if ((qs & windowing::QS::SENDMESSAGE) != 0) {
        ready |= missed_wake_bit(MissedWakeSource::SentMessage);
    }
    if ((qs & windowing::QS::INPUT) != 0) {
        ready |= missed_wake_bit(MissedWakeSource::Input);
    }
    if (null_posted) ready |= missed_wake_bit(MissedWakeSource::NativeAction);
    if (m_sources.paint != nullptr &&
        m_sources.paint->find_window_needing_paint(m_tid, 0) != 0) {
        ready |= missed_wake_bit(MissedWakeSource::Paint);
    }
    if (m_sources.ext != nullptr) {
        windowing::HWND hwnd = 0;
        u64 timer_id = 0;
        GuestAddr callback = 0;
        if (m_sources.ext->find_expired_timer(hwnd, timer_id, callback, m_tid,
                                              /*consume=*/false)) {
            ready |= missed_wake_bit(MissedWakeSource::Timer);
        }
    }
    return ready;
}

void MessageParkAudit::snapshot() {
    m_ready_before = ready_sources();
    m_timer_due_ms = m_sources.ext != nullptr
                         ? m_sources.ext->next_timer_due_ms(m_tid)
                         : 0xFFFFFFFFu;
    m_generation = m_sources.queue.wake_generation(m_tid);
}

void MessageParkAudit::report(bool handle_ready) {
    u32 newly = ready_sources() & ~m_ready_before;
    if (handle_ready) newly |= missed_wake_bit(MissedWakeSource::WaitedHandle);
    // A timer already armed to fall due within the park ends it on its own
    // schedule; only one armed or moved earlier during the park was missed.
    if (m_timer_due_ms <= m_timer.parked_ms()) {
        newly &= ~missed_wake_bit(MissedWakeSource::Timer);
    }
    newly &= m_relevant;
    if (newly == 0) return;
    const auto generation = m_sources.queue.wake_generation(m_tid) != m_generation
                                ? WakeGeneration::Moved
                                : WakeGeneration::Unchanged;
    note_missed_wakes(newly, m_site, m_tid,
                      m_tid == m_sources.queue.primary_thread_id(), generation,
                      m_timer.cap_ms());
}

} // namespace vitreo::winapi::user32
