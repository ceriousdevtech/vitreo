#pragma once
/// @file hwnd_manager.hpp
/// @brief HWND allocation, tracking, and hierarchy management (WINDOW-001)

#include "window_types.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <unordered_map>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace vitreo::windowing {

class HwndManager {
public:
    HwndManager();

    /// Use a desktop-wide HWND allocator. The callback must return a nonzero
    /// handle that is unique across all guest processes on the desktop.
    void set_handle_allocator(std::function<HWND()> allocator);

    enum class ChildOrderAction { Append, Remove, Reorder };
    struct ChildOrderEvent { ChildOrderAction action; HWND hwnd, parent, after; };
    /// Desktop ordering transport. Called under the model lock; must not
    /// reenter any window manager. No guest or GUI callbacks are permitted.
    void set_child_order_observer(std::function<void(const ChildOrderEvent&)> observer);
    /// One change to the desktop's Z order of top-level windows. `moved` (top
    /// first) now stands together at the top of its band (after == HWND_TOP),
    /// at the very bottom (HWND_BOTTOM) or directly below `after`; `removed`
    /// has left the order. `topmost` is the WS_EX_TOPMOST state of every
    /// top-level window of this manager, which the change may have altered.
    struct TopLevelOrderEvent {
        std::vector<HWND> moved;
        HWND after{HWND_TOP};
        HWND removed{NULL_HWND};
        std::vector<std::pair<HWND, bool>> topmost;
    };
    /// Desktop Z-order transport: the desktop is one list for every process,
    /// so a window raised here also goes above the windows of the others.
    /// Same contract as the child-order observer (model lock held).
    void set_top_level_order_observer(
        std::function<void(const TopLevelOrderEvent&)> observer);
    /// Desktop visibility transport: called with a window's `visible` state
    /// when it is created and whenever update_geometry changes it, so peer
    /// processes answer IsWindowVisible for this HWND from the same state.
    /// Same contract as the child-order observer (model lock held).
    void set_visibility_observer(std::function<void(HWND, bool)> observer);
    void child_style_changed(HWND hwnd,u32 previous_style);

    /// Create a window from data. Assigns a new HWND and stores it.
    HWND create(const WindowData& data);

    /// Destroy a window and remove it from its parent's children list.
    void destroy(HWND hwnd);

    /// Change a window's parent and maintain both hierarchy child lists.
    /// A parent owned by another process need not exist in this manager.
    bool set_parent(HWND hwnd, HWND parent, HWND& previous_parent);

    /// Find window data by handle.
    WindowData* find(HWND hwnd);
    const WindowData* find(HWND hwnd) const;

    /// Return a stable copy of the window's owning guest thread ID.
    ///
    /// Message routing uses this instead of retaining a WindowData pointer
    /// while other guest threads may create or destroy windows.
    std::optional<u32> owner_thread_id(HWND hwnd) const;

    /// Return a copy of the window's client rectangle, read under the
    /// manager's lock (a WindowData pointer from find() may be freed by a
    /// concurrent DestroyWindow on another thread).
    std::optional<Rect> client_rect(HWND hwnd) const;

    /// A borrowed identity that expires when this window is removed.
    /// Desktop and message-only windows have no drawable window lifetime.
    [[nodiscard]] std::weak_ptr<const void> drawable_lifetime(HWND hwnd);

    /// Enumerate direct children of a parent.
    std::vector<HWND> enum_children(HWND parent) const;

    /// Message-only windows (hWndParent == HWND_MESSAGE), oldest first.
    std::vector<HWND> message_only_windows() const;
    /// True if thread @p tid owns any window (SetThreadDesktop's rule).
    [[nodiscard]] bool thread_has_windows(u32 tid) const;

    /// Return the topmost immediate child containing a point in parent-client
    /// coordinates, applying the CWP_SKIP* flags. If no eligible child
    /// contains the point, return the parent; return NULL when the parent is
    /// invalid or the point lies outside its client area.
    HWND child_window_from_point(HWND parent, Point point, u32 flags) const;
    /// RealChildWindowFromPoint: like child_window_from_point with
    /// CWP_SKIPINVISIBLE, except that a group box is passed over when another
    /// child lies under it at the point (Learn; measured, cbt_create_probe
    /// realchild_*: hidden children skipped, disabled, WS_EX_TRANSPARENT and
    /// HTTRANSPARENT children returned, a group box alone returned).
    HWND real_child_window_from_point(HWND parent, Point point) const;

    /// Learn WindowFromPoint: the topmost visible, enabled window whose
    /// window rect contains the screen point. Hidden and disabled windows
    /// are skipped; a static-text control yields the window beneath it.
    /// Returns NULL when no window contains the point.
    HWND window_from_point(Point screen) const;

    /// window_from_point with the windows in @p passed (those that answered
    /// WM_NCHITTEST with HTTRANSPARENT) and every window a thread other than
    /// @p thread_id owns seen through, as static controls are: a passed child
    /// yields the sibling beneath it, then its parent; a passed top-level
    /// window the top-level window beneath it.
    HWND window_from_point_beneath(Point screen, const std::vector<HWND>& passed,
                                   u32 thread_id) const;

    /// Reorder a window among its siblings in z-order.
    /// insert_after follows Win32 SetWindowPos semantics (HWND_TOP/BOTTOM or sibling HWND).
    bool set_z_order(HWND hwnd, HWND insert_after);

    /// Find a window by class name and/or title.
    /// Empty class_name or title means "match any".
    HWND find_window(std::wstring_view class_name, std::wstring_view title) const;

    /// Get desktop HWND (always exists)
    HWND desktop() const noexcept { return HWND_DESKTOP; }

    /// Get count of windows (excluding desktop)
    usize count() const;

    /// Geometry-only immutable snapshot under the owning lock. Consumers may
    /// calculate visibility without retaining WindowData pointers across calls.
    struct Geometry {
        HWND hwnd, parent;
        u32 style, ex_style, class_style;
        Rect rect, client_rect;
        Point client_offset;
        bool visible, minimized, hidden_by_owner;
        usize z_order;
    };
    [[nodiscard]] std::vector<Geometry> geometry_snapshot() const;
    /// Commit geometry/style/visibility as one short owner-locked operation.
    /// The callback must only edit state; no callbacks, IPC, GDI or host calls.
    /// Returns the committed values, not a pointer that outlives the lock.
    [[nodiscard]] std::optional<Geometry> update_geometry(HWND hwnd,
        const std::function<void(WindowData&)>& update);

    /// Invoke @p fn for every tracked HWND (excluding the desktop).
    /// Used by GDI screen-DC BitBlt to locate windows covering a screen point.
    template <typename Fn>
    void for_each_hwnd(Fn&& fn) const {
        std::shared_lock lock(m_mutex);
        for (const auto& [hwnd, data] : m_windows) {
            (void)data;
            if (hwnd == HWND_DESKTOP) {
                continue;
            }
            fn(hwnd);
        }
    }

    /// The same with each window's data, for reading only. @p fn must not
    /// call back into the manager.
    template <typename Fn>
    void for_each_window(Fn&& fn) const {
        std::shared_lock lock(m_mutex);
        for (const auto& [hwnd, data] : m_windows) {
            if (hwnd != HWND_DESKTOP) fn(hwnd, data);
        }
    }

    /// Check if an HWND is valid
    bool is_valid(HWND hwnd) const;

    /// True while any window belongs to class registration @p class_id
    /// (UnregisterClass: ERROR_CLASS_HAS_WINDOWS).
    bool any_window_of_class(u32 class_id) const;

    /// Apply masked UxTheme WTNCA_* state to a window.
    bool set_theme_nonclient_attributes(HWND hwnd, u32 mask, u32 attributes);

    /// Return a stable copy of the current UxTheme WTNCA_* state.
    std::optional<u32> theme_nonclient_attributes(HWND hwnd) const;

    /// Mouse capture: set/get/release
    HWND set_capture(HWND hwnd);
    void release_capture();
    HWND get_capture() const noexcept {
        return m_capture_hwnd.load(std::memory_order_acquire);
    }

private:
    static constexpr u32 kWsExTopmost = 0x00000008u;
    HWND window_from_point_through(
        Point screen,
        const std::function<bool(HWND, const WindowData&)>& see_through) const;
    [[nodiscard]] bool is_topmost_unlocked(HWND hwnd) const;
    [[nodiscard]] usize top_of_band_unlocked(const std::vector<HWND>& siblings,
                                             bool topmost) const;
    void set_topmost_unlocked(HWND hwnd, bool topmost);
    /// The owned windows it moved, top first; they stand directly above
    /// @p owner.
    std::vector<HWND> raise_owned_above_unlocked(std::vector<HWND>& siblings, HWND owner);
    void publish_top_level_order_unlocked(std::vector<HWND> moved, HWND after);
    void publish_top_level_removed_unlocked(HWND hwnd);
    HWND allocate_handle();
    void remove_from_parent_unlocked(HWND hwnd);

    mutable std::shared_mutex m_mutex;
    std::unordered_map<HWND, WindowData> m_windows;
    std::unordered_map<HWND, std::shared_ptr<const void>> m_drawable_lifetimes;
    HWND m_next_handle;
    std::function<HWND()> m_handle_allocator;
    std::function<void(const ChildOrderEvent&)> m_child_order_observer;
    std::function<void(HWND, bool)> m_visibility_observer;
    std::function<void(const TopLevelOrderEvent&)> m_top_level_order_observer;
    std::atomic<HWND> m_capture_hwnd{NULL_HWND};  // Mouse capture window

    static constexpr HWND FIRST_HWND = 0x00010000;
};

} // namespace vitreo::windowing
