// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file missed_wake_audit.hpp
/// @brief VITREO_MISSED_WAKE_AUDIT: evidence for the message-wait safety caps.
///
/// GetMessage, MsgWaitForMultipleObjects and the GUI-thread park of
/// WaitForSingleObject bound each park with a cap that only matters when a
/// readiness change fails to wake the parked thread. With the switch on, a
/// park that ran its whole cap and is followed by a source that was not ready
/// before it is counted per source and logged once per (source, thread role)
/// with the prefix "[vitreo] missed-wake". With it off a park costs one
/// latched-bool branch.

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/ntdll_switches.hpp"

#include <chrono>

namespace vitreo::winapi::inline ntdll {

enum class MissedWakeSource : u8 {
    PostedMessage,
    SentMessage,
    Input,
    Paint,
    Timer,
    NativeAction,  ///< a queued native action and its WM_NULL carrier
    WaitedHandle,
};
inline constexpr u32 kMissedWakeSourceCount = 7;

[[nodiscard]] constexpr u32 missed_wake_bit(MissedWakeSource source) noexcept {
    return 1u << static_cast<u32>(source);
}

[[nodiscard]] inline bool missed_wake_audit_enabled() noexcept {
    return switches::ntdll::missed_wake_audit.enabled();
}

/// The message queue's wake generation across the park. Moved means a wake
/// was raised for the thread but did not reach this park.
enum class WakeGeneration : u8 { NotTracked, Unchanged, Moved };

/// Count every source in @p sources (a mask of missed_wake_bit) and log the
/// first of each per (source, host main thread or not, @p primary_thread).
void note_missed_wakes(u32 sources, const char* site, u32 tid,
                       bool primary_thread, WakeGeneration generation,
                       u32 cap_ms);

/// Parks counted for @p source since start-up or the last reset.
[[nodiscard]] u64 missed_wake_count(MissedWakeSource source) noexcept;
void reset_missed_wake_counts() noexcept;

/// Times one park and reports whether it ran its whole cap. Constructed once
/// per wait; the switch is read there.
class CappedParkTimer {
public:
    explicit CappedParkTimer(u32 cap_ms) noexcept
        : m_enabled(missed_wake_audit_enabled()), m_cap_ms(cap_ms) {}

    [[nodiscard]] bool enabled() const noexcept { return m_enabled; }
    [[nodiscard]] u32 cap_ms() const noexcept { return m_cap_ms; }

    /// Before a park bounded by @p park_ms. Only a park the cap bounds is
    /// timed: a shorter one ends on a deadline or a timer, not the cap.
    /// True when this park is timed.
    bool begin(u32 park_ms) noexcept {
        m_expired = false;
        m_timing = m_enabled && park_ms >= m_cap_ms;
        if (m_timing) m_start = std::chrono::steady_clock::now();
        return m_timing;
    }
    /// After the park. True when it was timed and lasted the whole cap.
    bool end() noexcept {
        if (!m_timing) return false;
        m_timing = false;
        m_parked_ms = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - m_start).count());
        m_expired = m_parked_ms >= m_cap_ms;
        return m_expired;
    }
    /// end()'s answer for the last park, until the next begin().
    [[nodiscard]] bool expired() const noexcept { return m_expired; }
    /// How long the last timed park lasted.
    [[nodiscard]] u64 parked_ms() const noexcept { return m_parked_ms; }

private:
    bool m_enabled;
    bool m_timing{false};
    bool m_expired{false};
    u32 m_cap_ms;
    u64 m_parked_ms{0};
    std::chrono::steady_clock::time_point m_start{};
};

} // namespace vitreo::winapi::ntdll
