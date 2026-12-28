// SPDX-License-Identifier: LGPL-2.1-only

/// @file frame_generation.hpp
/// @brief Frame generation: the user's switch, and which picture is shown when.
///
/// With it on, a picture made from two finished frames of the program is shown
/// between them, so motion on the screen has twice the steps. The program does
/// not run faster, and nothing it can ask about its frames changes: the
/// pictures are made and shown behind its Present call.
///
/// A frame waits half a frame time for the picture that goes before it. When
/// that does not pay -- too few frames a second to follow the motion, or about
/// as many as the display shows -- frames are shown as they come.
///
/// Off unless the user turns it on (View > Frame Generation). Direct3D 8 to
/// 12, Vulkan and OpenGL programs have it; DirectDraw ones do not.

#pragma once

#include <vitreo/common.hpp>

#include <deque>

namespace vitreo::graphics {

void set_frame_generation(bool on) noexcept;
[[nodiscard]] bool frame_generation() noexcept;

/// The timing of one swap chain's pictures. It knows no display and no GPU:
/// the caller says when a frame is finished, when a picture is made and when
/// the display refreshes, all in seconds of one clock, and does as told.
class FramePacing {
public:
    struct Picture {
        enum class Kind : u8 { None, Real, Generated };
        Kind kind = Kind::None;
        u64 frame = 0;  ///< the frame; for a generated one, the frame it leads to
        bool operator==(const Picture&) const = default;
    };

    /// What came of the picture before a frame.
    enum class Outcome : u8 {
        Made,
        Identical,  ///< the two frames do not differ
        Cut,        ///< they show different scenes
        Failed,     ///< the GPU did not finish it
    };

    explicit FramePacing(double refreshes_per_second) noexcept;

    /// Frame @p frame (they count up) is finished since @p at. @p comparable:
    /// the frame before it is still there and of the same size. A frame with
    /// @p sync_interval n > 0 keeps its place in the order and is followed by
    /// the next one n refreshes later at the earliest; one with 0 gives way to
    /// a newer one. True: the picture before this frame is wanted now.
    [[nodiscard]] bool finished(u64 frame, double at, u32 sync_interval, bool comparable);

    /// The picture finished() asked for is there since @p at, or never will be.
    void generated(u64 frame, double at, Outcome outcome);

    /// The display refreshes: what it shows from now on, or None to leave
    /// what it shows. @p interval: seconds between two refreshes, if known.
    [[nodiscard]] Picture refresh(double at, double interval = 0.0);

    /// Whether @p picture is still to be shown.
    [[nodiscard]] bool waiting(const Picture& picture) const noexcept;
    /// Whether pictures are wanted at the present rates. While they are not,
    /// no frame waits for one.
    [[nodiscard]] bool active() const noexcept { return m_active; }
    /// Frames the program finishes in a second, as far as is known.
    [[nodiscard]] double rate() const noexcept { return m_interval > 0.0 ? 1.0 / m_interval : 0.0; }

private:
    struct Due {
        Picture picture;
        double at;
        u32 sync_interval;
        bool in_order;  ///< shown itself, never replaced by a newer picture
    };
    void judge_rate(double at) noexcept;
    void judge_making(bool late, double at) noexcept;
    void drop_hidden(double at);

    std::deque<Due> m_queue;   ///< in the order of their content
    double m_refresh_interval;
    u64 m_refreshes = 0;
    u64 m_next_real = 0;       ///< the refresh the next synchronized frame may have
    double m_last_at = 0.0;    ///< when the last frame was finished
    double m_interval = 0.0;   ///< the frame time, smoothed
    u32 m_intervals = 0;       ///< frame times it was made from
    u64 m_making = 0;          ///< the frame whose picture is being made
    double m_making_since = 0.0;
    double m_making_time = 0.0015;  ///< how long one takes, smoothed
    u32 m_late = 0;
    u32 m_failed = 0;
    double m_try_again = 0.0;
    bool m_active = false;
};

/// When, within a refresh, the picture for the display is picked.
///
/// A window is shown with the rest of the screen: right after one refresh
/// macOS collects what it shows two refreshes later. A picture picked shortly
/// before that is as new as it can be. In full screen a picture goes to the
/// display by itself and is there at the next refresh, which on a display of
/// variable rate waits for it: picked later, it only makes the step longer.
class PickTime {
public:
    /// A picture was on the display @p seconds after it was picked.
    void shown(double seconds, double refresh_interval) noexcept;
    /// How long to wait before the pick when the next refresh is
    /// @p until_refresh seconds away.
    [[nodiscard]] double wait(double until_refresh) const noexcept;

private:
    u32 m_direct = 0;  ///< grows with pictures that were there at once, shrinks with others
};

}  // namespace vitreo::graphics
