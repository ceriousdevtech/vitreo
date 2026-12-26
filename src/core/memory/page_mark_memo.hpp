// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file page_mark_memo.hpp
/// @brief Per-thread memory of pages already marked modified, for registries
///        whose marks are sticky.
///
/// A guest that keeps data on writable+executable pages reports every
/// interlocked store to them, and each report took a process-wide shared lock
/// to set a bit that was already set. A mark never goes away while the set of
/// registered ranges stands, so a thread that has marked a page under one
/// layout id has nothing left to do for that page until the id changes.
#pragma once

#include <vitreo/types.hpp>

#include <array>
#include <atomic>

namespace vitreo {

/// A value no registry in this process has carried before (never 0).
[[nodiscard]] inline u64 next_registry_layout_id() noexcept {
    static std::atomic<u64> ids{0};
    return ids.fetch_add(1, std::memory_order_relaxed) + 1;
}

/// @p Tag separates the memos of different registry types.
template <class Tag>
class PageMarkMemo {
public:
    static constexpr u32 kPageShift = 12;

    /// Whether [addr, addr + size) lies in one page.
    [[nodiscard]] static bool single_page(GuestAddr addr, usize size) noexcept {
        return size != 0 && size <= (usize{1} << kPageShift) &&
               (addr >> kPageShift) == ((addr + size - 1) >> kPageShift);
    }
    [[nodiscard]] static bool done(u64 layout, GuestAddr addr) noexcept {
        const u64 page = addr >> kPageShift;
        const Slot& s = t_slots[page % kSlots];
        return layout != 0 && s.layout == layout && s.page == page;
    }
    static void remember(u64 layout, GuestAddr addr) noexcept {
        const u64 page = addr >> kPageShift;
        t_slots[page % kSlots] = Slot{layout, page};
    }

    /// Whether marking the touched page settles it for good: every range that
    /// meets the page must hold all of it. A range covering part of a page
    /// may not have been touched by this write, only by the next one.
    [[nodiscard]] static bool settles(GuestAddr addr, GuestAddr base,
                                      GuestAddr end) noexcept {
        const GuestAddr lo = addr >> kPageShift << kPageShift;
        const GuestAddr hi = lo + (GuestAddr{1} << kPageShift);
        const bool meets = base < hi && lo < end;
        const bool holds = base <= lo && hi <= end &&
                           (base & ((GuestAddr{1} << kPageShift) - 1)) == 0;
        return !meets || holds;
    }

private:
    struct Slot {
        u64 layout{0};
        u64 page{0};
    };
    static constexpr usize kSlots = 64;
    static inline constinit thread_local std::array<Slot, kSlots> t_slots{};
};

}  // namespace vitreo
