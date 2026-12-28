// SPDX-License-Identifier: LGPL-2.1-only

/// @file frame_generation.cpp
/// @brief Implementation of the switch and the pacing. See frame_generation.hpp.

#include "graphics/common/frame_generation.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>

namespace vitreo::graphics {

namespace {

std::atomic<bool> g_on{false};

// Below about 25 frames a second things move too far from one to the next to
// be followed; above 0.9 of the display's rate there is no room for a picture
// between two frames. Between starting and stopping lies a gap, so that a
// rate at the limit does not switch back and forth.
constexpr double kSlowest = 25.0, kSlowestToStart = 28.0;
constexpr double kFastest = 0.90, kFastestToStart = 0.85;
/// Frame times seen before the first picture: a loading screen is not a rate.
constexpr u32 kSettled = 6;
/// A frame this many frame times after the last: a pause, not motion.
constexpr double kHitch = 2.5;
/// A pause after which the rate before it says nothing.
constexpr double kForgotten = 1.0;
/// How much of a new frame time goes into the smoothed one, at the least, and
/// how far a single one may be off.
constexpr double kShare = 0.1, kShortest = 0.5, kLongest = 1.6;
/// Pictures that came too late, more than were in time, before a break.
constexpr u32 kTooLate = 4;
constexpr double kBreak = 2.0;
/// Every picture has a refresh to itself while two a frame are at most this
/// many a refresh; one that is due then waits for its turn, unless it is
/// already later than this part of a refresh.
constexpr double kRoom = 1.02, kBehind = 0.5;
/// Pictures the GPU failed to make, one after the other, before no more are asked for.
constexpr u32 kTooManyFailed = 3;

/// A window's picture is picked this long, in seconds, before the refresh
/// after which macOS collects it. By then it must have been copied into the
/// layer, on a GPU that draws the program's next frame.
constexpr double kAhead = 0.004;
/// Less than this many refreshes from the pick to the display: full screen. A
/// window's picture takes two at the least.
constexpr double kAtOnce = 1.25;
/// One picture alone does not tell the two apart.
constexpr u32 kSure = 16;

}  // namespace

void set_frame_generation(bool on) noexcept { g_on.store(on, std::memory_order_relaxed); }
bool frame_generation() noexcept { return g_on.load(std::memory_order_relaxed); }

FramePacing::FramePacing(double refreshes_per_second) noexcept
    : m_refresh_interval(refreshes_per_second > 0.0 ? 1.0 / refreshes_per_second : 1.0 / 60.0) {}

void FramePacing::judge_rate(double at) noexcept {
    const double frames = rate(), refreshes = 1.0 / m_refresh_interval;
    if (m_failed >= kTooManyFailed || at < m_try_again) {
        m_active = false;
    } else if (m_active) {
        m_active = frames >= kSlowest && frames <= kFastest * refreshes;
    } else {
        m_active = m_intervals >= kSettled && frames >= kSlowestToStart && frames <= kFastestToStart * refreshes;
    }
}

void FramePacing::judge_making(bool late, double at) noexcept {
    if (!late) {
        m_late -= std::min(m_late, 1u);
        return;
    }
    if (++m_late < kTooLate) return;
    m_late = 0;
    m_try_again = at + kBreak;
}

/// Drop what no refresh after @p at will show, because something newer is due.
/// A display that does not refresh must not keep the program's textures.
void FramePacing::drop_hidden(double at) {
    bool hidden = false;
    for (usize i = m_queue.size(); i-- > 0;) {
        if (hidden && !m_queue[i].in_order) {
            m_queue.erase(m_queue.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            hidden = m_queue[i].at <= at;
        }
    }
}

bool FramePacing::finished(u64 frame, double at, u32 sync_interval, bool comparable) {
    const double since = at - m_last_at;
    const bool known = m_last_at > 0.0 && since > 0.0 && since < kForgotten;
    const bool hitch = known && m_intervals > 0 && since > kHitch * m_interval;
    m_last_at = at;
    if (!known || !comparable) {
        m_intervals = 0;
        m_interval = 0.0;
    } else if (m_intervals++ == 0) {
        m_interval = since;
    } else {
        const double share = std::max(kShare, 1.0 / m_intervals);
        m_interval += share * (std::clamp(since, kShortest * m_interval, kLongest * m_interval) - m_interval);
    }
    judge_rate(at);
    // One at a time: a GPU that has not finished the last picture is behind.
    if (m_making != 0) {
        judge_making(true, at);
        m_making = 0;
    }
    if (!m_active || !comparable || hitch) {
        m_queue.push_back({{Picture::Kind::Real, frame}, at, sync_interval, sync_interval > 0});
        drop_hidden(at);
        return false;
    }
    // The picture is shown as soon as it is there, the frame half a frame time
    // later, whether or not the picture came.
    m_making = frame;
    m_making_since = at;
    m_queue.push_back({{Picture::Kind::Real, frame},
                       at + std::min(m_making_time, m_interval * 0.25) + m_interval * 0.5,
                       sync_interval,
                       sync_interval > 1});
    drop_hidden(at);
    return true;
}

void FramePacing::generated(u64 frame, double at, Outcome outcome) {
    const auto real = std::ranges::find(m_queue, Picture{Picture::Kind::Real, frame}, &Due::picture);
    if (outcome == Outcome::Failed) {
        ++m_failed;
    } else {
        m_failed = 0;
    }
    if (outcome != Outcome::Made) {
        // Nothing goes before the frame: it has waited long enough.
        if (real != m_queue.end()) real->at = std::min(real->at, at);
        if (m_making == frame) m_making = 0;
        return;
    }
    if (m_making != frame) return;  // given up
    m_making = 0;
    m_making_time += kShare * (std::clamp(at - m_making_since, 0.0, 0.05) - m_making_time);
    const bool late = real == m_queue.end() || at >= real->at;
    judge_making(late, at);
    if (late) return;
    m_queue.insert(real, {{Picture::Kind::Generated, frame}, at, real->sync_interval, real->in_order});
}

FramePacing::Picture FramePacing::refresh(double at, double interval) {
    if (interval > 0.0) m_refresh_interval = interval;
    const u64 now = m_refreshes++;
    const bool room = 2.0 * rate() * m_refresh_interval <= kRoom;
    const double newest = room ? at - kBehind * m_refresh_interval : at;
    auto shown = m_queue.end();
    for (auto due = m_queue.begin(); due != m_queue.end(); ++due) {
        const bool synchronized = due->picture.kind == Picture::Kind::Real && due->sync_interval > 0;
        if (synchronized && now < m_next_real) break;
        if (due->at <= (shown == m_queue.end() ? at : newest)) shown = due;
        if (due->in_order) break;
    }
    if (shown == m_queue.end()) return {};
    const Due due = *shown;
    m_queue.erase(m_queue.begin(), shown + 1);
    if (due.picture.kind == Picture::Kind::Real) m_next_real = now + due.sync_interval;
    return due.picture;
}

bool FramePacing::waiting(const Picture& picture) const noexcept {
    return std::ranges::find(m_queue, picture, &Due::picture) != m_queue.end();
}

void PickTime::shown(double seconds, double refresh_interval) noexcept {
    if (seconds < kAtOnce * refresh_interval) {
        m_direct = std::min(m_direct + 1, kSure);
    } else if (m_direct > 0) {
        --m_direct;
    }
}

double PickTime::wait(double until_refresh) const noexcept {
    return m_direct > kSure / 2 ? 0.0 : std::clamp(until_refresh - kAhead, 0.0, 0.1);
}

}  // namespace vitreo::graphics
