/// @file test_frame_generation.cpp
/// @brief graphics::FramePacing: which picture a display shows when, on a
///        clock of the tests' own.

#include <gtest/gtest.h>
#include "graphics/common/frame_generation.hpp"

#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <utility>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

using Picture = FramePacing::Picture;
using Kind = Picture::Kind;
using Outcome = FramePacing::Outcome;

/// A program that finishes frames, a GPU that makes pictures and a display
/// that refreshes, all on one fake clock.
class Show {
public:
    struct Shown {
        double at;
        Picture picture;
    };

    explicit Show(double hz) : m_hz(hz), pacing(hz) {}

    /// Frames as far apart as @p frame_time says, for @p seconds.
    void play(double seconds, const std::function<double()>& frame_time) {
        const double end = m_now + seconds;
        double next_frame = m_now + frame_time();
        while (true) {
            const double next_refresh = 1.0 + static_cast<double>(m_refreshes + 1) / m_hz;
            const double next_made = m_made_at.value_or(1e9);
            m_now = std::min({next_frame, next_refresh, next_made});
            if (m_now > end) {
                m_now = end;
                return;
            }
            if (m_now == next_refresh && !visible) {
                ++m_refreshes;
            } else if (m_now == next_made) {
                m_made_at.reset();
                pacing.generated(m_making, m_now, outcome);
            } else if (m_now == next_frame) {
                if (most_waiting != 0 && waiting() >= most_waiting) {
                    next_frame = next_refresh + 1e-5;
                    continue;
                }
                finish();
                next_frame = m_now + frame_time();
            } else {
                ++m_refreshes;
                refresh();
            }
        }
    }
    void play(double seconds, double fps) {
        play(seconds, [=] { return 1.0 / fps; });
    }

    void finish() {
        const u64 frame = ++m_frame;
        finished_at[frame] = m_now;
        if (pacing.finished(frame, m_now, sync_interval, comparable)) {
            ++asked;
            m_making = frame;
            m_made_at = m_now + making_takes;
        }
    }

    void refresh() {
        const Picture picture = pacing.refresh(m_now);
        const double before = m_content;
        if (picture.kind != Kind::None) {
            shown.push_back({m_now, picture});
            m_content = finished_at.at(picture.frame);
            if (picture.kind == Kind::Generated) m_content = (m_content + finished_at.at(picture.frame - 1)) / 2;
        }
        const double off = m_content - before - 1.0 / m_hz;
        m_off += off * off;
        ++m_steps;
    }

    void wait(double seconds) {
        m_now += seconds;
        m_refreshes = static_cast<u64>((m_now - 1.0) * m_hz);
    }
    /// Frames finished and not yet shown.
    [[nodiscard]] u32 waiting() const {
        u32 n = 0;
        for (const auto& [frame, at] : finished_at) n += pacing.waiting({Kind::Real, frame}) ? 1 : 0;
        return n;
    }
    void forget() {
        shown.clear();
        asked = 0;
        m_first = m_frame + 1;
        m_off = 0;
        m_steps = 0;
    }

    [[nodiscard]] u32 count(Kind kind) const {
        u32 n = 0;
        for (const Shown& s : shown) n += s.picture.kind == kind ? 1 : 0;
        return n;
    }
    /// The longest a frame was kept back, of those that were shown.
    [[nodiscard]] double longest_wait() const {
        double longest = 0;
        for (const Shown& s : shown) {
            if (s.picture.kind == Kind::Real && s.picture.frame >= m_first) {
                longest = std::max(longest, s.at - finished_at.at(s.picture.frame));
            }
        }
        return longest;
    }
    /// Content never goes back, and nothing is shown twice.
    void expect_forward() const {
        double last = -1;
        for (const Shown& s : shown) {
            const double content = static_cast<double>(s.picture.frame) - (s.picture.kind == Kind::Generated ? 0.5 : 0.0);
            EXPECT_GT(content, last);
            last = content;
        }
    }
    /// How unevenly things move, in seconds: what the content moves on from
    /// one refresh to the next is off a steady motion, root mean square.
    [[nodiscard]] double unevenness() const { return std::sqrt(m_off / m_steps); }

private:
    double m_hz;
    double m_now = 1.0;
    u64 m_frame = 0, m_making = 0, m_first = 1, m_refreshes = 0;
    double m_content = 0.0, m_off = 0.0;
    u32 m_steps = 0;
    std::optional<double> m_made_at;

public:
    FramePacing pacing;
    double making_takes = 0.0015;
    Outcome outcome = Outcome::Made;
    u32 sync_interval = 0;
    u32 most_waiting = 0;  ///< with more, the program waits (0: never)
    bool comparable = true;
    bool visible = true;   ///< false: the display does not refresh
    u32 asked = 0;
    std::vector<Shown> shown;
    std::map<u64, double> finished_at;
};

/// Frame times that vary as a program's do.
std::function<double()> about(double fps) {
    return [fps, random = std::make_shared<std::mt19937>(7)] {
        std::normal_distribution<double> off(0.0, 0.0012);
        return std::max(1.0 / fps + off(*random), 0.004);
    };
}

TEST(FrameGeneration, TheSwitchIsOffUntilTheUserTurnsItOn) {
    EXPECT_FALSE(frame_generation());
    set_frame_generation(true);
    EXPECT_TRUE(frame_generation());
    set_frame_generation(false);
    EXPECT_FALSE(frame_generation());
}

TEST(FrameGeneration, EveryRefreshHasAPictureAtHalfTheDisplaysRate) {
    Show show(120);
    show.play(1.0, 60);
    show.forget();
    show.play(1.0, 60);
    EXPECT_NEAR(show.shown.size(), 120, 2);
    show.expect_forward();
    for (usize i = 1; i < show.shown.size(); ++i) {
        EXPECT_NE(show.shown[i].picture.kind, show.shown[i - 1].picture.kind) << i;
    }
    // Half a frame time, the time a picture takes, and the wait for a refresh.
    EXPECT_LE(show.longest_wait(), 0.5 / 60 + 0.0015 + 1.0 / 120 + 1e-6);
}

TEST(FrameGeneration, APictureAndItsFrameDoNotShareARefreshWhenBothHaveRoom) {
    // Frames a little off a steady rate, at every phase to the refreshes: in
    // some of them a picture falls due just after a refresh and its frame just
    // before the next one.
    for (int phase = 0; phase < 9; ++phase) {
        SCOPED_TRACE(phase);
        Show show(120);
        show.wait(phase * 0.00093);
        std::mt19937 random(5);
        std::normal_distribution<double> off(0.0, 0.0004);
        double ideal = 0.0, last = 0.0;
        const auto frame_time = [&] {
            ideal += 1.0 / 60.0;
            const double before = std::exchange(last, ideal + off(random));
            return std::max(last - before, 0.001);
        };
        show.play(1.0, frame_time);
        show.forget();
        show.play(4.0, frame_time);
        EXPECT_GE(show.shown.size(), 4 * 119u);
        EXPECT_LT(show.longest_wait(), 0.0225);
        show.expect_forward();
    }
}

TEST(FrameGeneration, AnUnevenProgramLooksSmootherAndIsHardlyLater) {
    Show with(120), without(120);
    without.pacing = FramePacing(1.0);  // never room for pictures
    for (Show* show : {&with, &without}) {
        show->play(1.0, about(70));
        show->forget();
        show->play(20.0, about(70));
        show->expect_forward();
    }
    EXPECT_EQ(without.asked, 0u);
    EXPECT_GE(with.shown.size(), 20u * 112);
    EXPECT_LE(without.shown.size(), 20u * 71);
    EXPECT_LT(with.unevenness(), without.unevenness() * 0.7);
    EXPECT_LE(with.longest_wait(), 0.5 / 60 + 0.0015 + 1.0 / 120);
}

TEST(FrameGeneration, StepsAsideWhenFramesAreTooFewOrTooMany) {
    // Frames a second, on a display of 120 Hz, and whether they get pictures.
    for (const auto& [fps, wanted] : std::map<double, bool>{{20, false}, {30, true}, {60, true}, {100, true}, {112, false}, {240, false}}) {
        Show show(120);
        show.play(2.0, fps);
        EXPECT_EQ(show.pacing.active(), wanted) << fps;
        EXPECT_EQ(show.asked > 0, wanted) << fps;
        if (wanted) continue;
        // Each frame at the first refresh after it.
        EXPECT_LE(show.longest_wait(), 1.0 / 120 + 1e-6) << fps;
        EXPECT_EQ(show.count(Kind::Generated), 0u) << fps;
    }
}

TEST(FrameGeneration, ARateAtTheLimitDoesNotSwitchBackAndForth) {
    // 26.5 and 105 frames a second lie between starting and stopping.
    for (const auto& [middle, limit] : std::map<double, double>{{60, 26.5}, {61, 105}}) {
        Show show(120);
        show.play(2.0, limit);
        EXPECT_FALSE(show.pacing.active()) << limit;
        show.play(2.0, middle);
        EXPECT_TRUE(show.pacing.active()) << limit;
        show.play(2.0, limit);
        EXPECT_TRUE(show.pacing.active()) << limit;
    }
}

TEST(FrameGeneration, ALoadingScreenIsNotARate) {
    Show show(120);
    show.play(0.09, 60);  // five frames
    EXPECT_EQ(show.asked, 0u);
    show.play(0.2, 60);
    EXPECT_GT(show.asked, 0u);
    // After a second without frames it starts afresh.
    show.wait(1.5);
    show.forget();
    show.play(0.09, 60);
    EXPECT_EQ(show.asked, 0u);
}

TEST(FrameGeneration, FramesWithNothingBetweenThemDoNotWait) {
    for (const Outcome outcome : {Outcome::Identical, Outcome::Cut}) {
        Show show(120);
        show.outcome = outcome;
        show.making_takes = 0.0005;
        show.play(1.0, 60);
        show.forget();
        show.play(1.0, 60);
        EXPECT_GT(show.asked, 50u);
        EXPECT_EQ(show.count(Kind::Generated), 0u);
        EXPECT_NEAR(show.count(Kind::Real), 60, 1);
        EXPECT_LE(show.longest_wait(), 0.0005 + 1.0 / 120 + 1e-6);
    }
}

TEST(FrameGeneration, AFrameAfterAHitchIsShownAtOnce) {
    Show show(120);
    show.play(1.0, 60);
    show.wait(3.0 / 60);
    show.forget();
    show.finish();
    EXPECT_EQ(show.asked, 0u);
    show.refresh();
    ASSERT_FALSE(show.shown.empty());
    EXPECT_EQ(show.shown.back().picture.kind, Kind::Real);
    // The next one has its picture again.
    show.wait(1.0 / 60);
    show.finish();
    EXPECT_EQ(show.asked, 1u);
}

TEST(FrameGeneration, FramesOfAnotherSizeStartAfresh) {
    Show show(120);
    show.play(1.0, 60);
    show.forget();
    show.comparable = false;
    show.wait(1.0 / 60);
    show.finish();
    show.comparable = true;
    EXPECT_EQ(show.asked, 0u);
    EXPECT_FALSE(show.pacing.active());
    show.play(0.5, 60);
    EXPECT_TRUE(show.pacing.active());
}

TEST(FrameGeneration, LatePicturesDelayNoFrameBeyondItsSlot) {
    Show show(120);
    show.play(1.0, 60);
    show.forget();
    show.making_takes = 0.015;  // most of a frame time
    show.play(1.9, 60);
    // Half a frame time, a quarter for the making, and a refresh.
    EXPECT_LE(show.longest_wait(), 0.75 / 60 + 1.0 / 120 + 1e-6);
    EXPECT_NEAR(show.count(Kind::Real), 1.9 * 60, 2);
    EXPECT_LE(show.asked, 8u);  // a handful of tries, then a break
    EXPECT_FALSE(show.pacing.active());
    // Two seconds later it tries again, and stays with it if they are in time.
    show.making_takes = 0.0015;
    show.play(1.0, 60);
    EXPECT_TRUE(show.pacing.active());
}

TEST(FrameGeneration, AGpuThatFailsIsNotAskedForever) {
    Show show(120);
    show.outcome = Outcome::Failed;
    show.play(10.0, 60);
    EXPECT_EQ(show.asked, 3u);
    show.outcome = Outcome::Made;
    show.play(10.0, 60);
    EXPECT_EQ(show.asked, 3u);
    EXPECT_NEAR(show.count(Kind::Real), 20 * 60, 2);
}

TEST(FrameGeneration, SynchronizedFramesAreShownInOrderAndNoneIsLeftOut) {
    Show show(120);
    show.sync_interval = 1;
    // Two finished at a time, 100 pairs a second would be too many: 50 are.
    for (int i = 0; i < 50; ++i) {
        show.wait(1.0 / 50);
        show.finish();
        show.finish();
        for (int k = 0; k < 3; ++k) show.refresh();
    }
    EXPECT_EQ(show.count(Kind::Real) + show.count(Kind::Generated), show.shown.size());
    EXPECT_EQ(show.count(Kind::Real), 100u);
    show.expect_forward();
}

TEST(FrameGeneration, AnImmediateFrameGivesWayToANewerOne) {
    Show show(120);
    show.finish();
    show.finish();
    show.finish();
    EXPECT_EQ(show.waiting(), 1u) << "without a refresh";
    show.refresh();
    ASSERT_EQ(show.shown.size(), 1u);
    EXPECT_EQ(show.shown[0].picture, (Picture{Kind::Real, 3}));
    EXPECT_EQ(show.waiting(), 0u);
}

// A hidden window: the display asks for nothing. What it would not show any
// more must not hold the program's textures, or a program that does not wait
// for the display would have to.
TEST(FrameGeneration, FramesDoNotPileUpWhileNothingIsShown) {
    for (const double fps : {60.0, 240.0}) {
        Show show(120);
        show.play(1.0, fps);
        show.visible = false;
        for (int i = 0; i < 100; ++i) {
            show.play(1.0 / fps, fps);
            EXPECT_LE(show.waiting(), 2u) << fps;
        }
        show.visible = true;
        show.forget();
        show.play(0.5, fps);
        show.expect_forward();
        EXPECT_LT(show.longest_wait(), 0.021) << "what is shown is new again";
    }
}

TEST(FrameGeneration, ASyncIntervalHoldsTheProgramWithPicturesToo) {
    // The program could finish 200 frames a second, but waits while three are
    // still to be shown, each for two refreshes.
    for (const bool pictures : {false, true}) {
        Show show(120);
        show.outcome = pictures ? Outcome::Made : Outcome::Cut;
        show.sync_interval = 2;
        show.most_waiting = 3;
        show.play(2.0, 200);
        show.forget();
        show.play(2.0, 200);
        EXPECT_NEAR(show.count(Kind::Real), 120, 2) << pictures;
        EXPECT_NEAR(show.count(Kind::Generated), pictures ? 120 : 0, 2) << pictures;
        show.expect_forward();
    }
}

TEST(FrameGeneration, APictureForAWindowIsPickedLateAndOneForFullScreenAtOnce) {
    constexpr double kRefresh = 1.0 / 120;
    PickTime pick;
    EXPECT_NEAR(pick.wait(kRefresh), 0.0043, 0.0001) << "a window, until pictures say otherwise";
    EXPECT_EQ(pick.wait(0.003), 0.0) << "called late";
    for (int i = 0; i < 100; ++i) pick.shown(0.0206, kRefresh);
    EXPECT_GT(pick.wait(kRefresh), 0.0);
    // Full screen: there within a refresh, however late it was picked.
    int pictures = 0;
    for (; pick.wait(kRefresh) > 0.0 && pictures < 100; ++pictures) pick.shown(0.0078, kRefresh);
    EXPECT_LT(pictures, 15);
    for (int i = 0; i < 100; ++i) pick.shown(0.0082, kRefresh);
    pick.shown(0.0170, kRefresh);
    EXPECT_EQ(pick.wait(kRefresh), 0.0) << "one that was late changes nothing";
    // And a window again.
    for (pictures = 0; pick.wait(kRefresh) == 0.0 && pictures < 100; ++pictures) pick.shown(0.0166, kRefresh);
    EXPECT_LT(pictures, 15);
}

}  // namespace
