#pragma once
/// @file message_send.hpp
/// @brief PostQuitMessage/PostMessageW/SendMessageW (WIN32-055)

#include "windowing/contracts/syslink_markup.hpp"
#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "windowing/messages/message_queue.hpp"
#include "windowing/messages/message_types.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "winapi/user32/messages/control_toolbar.hpp"
#include "winapi/user32/messages/control_listview.hpp"
#include "winapi/user32/messages/control_comboex.hpp"
#include "winapi/user32/messages/control_tab.hpp"
#include "winapi/user32/messages/control_header.hpp"
#include "winapi/user32/messages/control_statusbar.hpp"
#include "winapi/user32/messages/control_treeview.hpp"
#include "winapi/user32/messages/control_richedit.hpp"
#include <memory>
#include <unordered_map>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <mutex>
#include <unordered_set>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline user32 {

// Progress bar / button / font message codes shared by message_send.cpp and
// the handle_control_message extract.
inline constexpr u32 PBM_SETRANGE   = 0x0401;
inline constexpr u32 PBM_SETPOS     = 0x0402;
inline constexpr u32 PBM_DELTAPOS   = 0x0403;
inline constexpr u32 PBM_SETSTEP    = 0x0404;
inline constexpr u32 PBM_STEPIT     = 0x0405;
inline constexpr u32 PBM_SETRANGE32 = 0x0406;
inline constexpr u32 PBM_GETPOS     = 0x0408;
inline constexpr u32 PBM_SETMARQUEE = 0x040A;
// CommCtrl.h (WM_USER + n, CCM_FIRST + 1). Several collide with RB_* values,
// so they are only interpreted for msctls_progress32.
inline constexpr u32 PBM_GETRANGE   = 0x0407;
inline constexpr u32 PBM_SETBARCOLOR = 0x0409;
inline constexpr u32 PBM_GETSTEP    = 0x040D;
inline constexpr u32 PBM_GETBKCOLOR = 0x040E;
inline constexpr u32 PBM_GETBARCOLOR = 0x040F;
inline constexpr u32 PBM_SETSTATE   = 0x0410;
inline constexpr u32 PBM_GETSTATE   = 0x0411;
inline constexpr u32 PBM_SETBKCOLOR = 0x2001;   // CCM_SETBKCOLOR
inline constexpr u32 PBST_NORMAL    = 0x0001;
inline constexpr u32 CLR_DEFAULT_COLOR = 0xFF000000u;
// Rebar messages (Commctrl.h) share the WM_USER+N space with PBM_* -- callers
// must be discriminated by window class, not message id alone.
inline constexpr u32 RB_SETBARINFO    = 0x0404;
inline constexpr u32 RB_INSERTBANDW   = 0x040A;
inline constexpr u32 RB_SETBANDINFOW  = 0x040B;
inline constexpr u32 RB_GETBANDCOUNT  = 0x040C;
inline constexpr u32 RB_GETROWCOUNT   = 0x040D;
inline constexpr u32 RB_GETBARHEIGHT  = 0x041B;
inline constexpr u32 RB_SHOWBAND      = 0x0410;
// Toolbar messages used during host chrome layout.
inline constexpr u32 TB_INSERTBUTTONA   = 0x0415;
inline constexpr u32 TB_BUTTONSTRUCTSIZE = 0x041E;
inline constexpr u32 TB_SETBUTTONSIZE   = 0x041F;
inline constexpr u32 TB_SETBITMAPSIZE   = 0x0420;
inline constexpr u32 TB_AUTOSIZE        = 0x0421;
inline constexpr u32 TB_GETBUTTONSIZE   = 0x043A;
inline constexpr u32 TB_ADDBUTTONSW     = 0x0444;
inline constexpr u32 BM_GETCHECK    = 0x00F0;
inline constexpr u32 BM_SETCHECK    = 0x00F1;
inline constexpr u32 BM_GETSTATE    = 0x00F2;
inline constexpr u32 BM_SETSTATE    = 0x00F3;
inline constexpr u32 BM_SETSTYLE    = 0x00F4;
inline constexpr u32 BM_CLICK      = 0x00F5;
inline constexpr u32 BST_UNCHECKED  = 0x0000;
inline constexpr u32 BST_CHECKED    = 0x0001;
inline constexpr u32 BST_INDETERMINATE = 0x0002;
inline constexpr u32 WM_SETFONT     = 0x0030;
inline constexpr u32 WM_GETFONT     = 0x0031;
inline constexpr u32 EM_LIMITTEXT    = 0x00C5; // identical to EM_SETLIMITTEXT
inline constexpr u32 EM_SETLIMITTEXT = 0x00C5;
inline constexpr u32 EM_GETLIMITTEXT = 0x00D5;

/// Callback for synchronous message dispatch (SendMessage)
using SendWndProcCallback = std::function<u64(windowing::HWND, u32, u64, u64, u64)>;

class MessageSendManager {
public:
    using GuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;
    /// comctl32 image-list services the native common controls use
    /// (create/add/pixels); comctl32 supplies them at process setup.
    struct ImageListServices {
        std::function<u32(i32, i32, u32)> create;
        std::function<i32(u32, i32, i32, const std::vector<u8>&, const std::vector<u8>&)> add_rgba;
        std::function<i32(u32, u32, u32)> add_bitmap;   ///< (himl, hbm, hbmMask)
        std::function<bool(u32, i32&, i32&)> size;
        std::function<i32(u32)> count;
        std::function<bool(u32, i32, std::vector<u8>&, i32&, i32&)> display_rgba;
        std::function<u64(u32)> generation;
    };

    MessageSendManager(
        windowing::HwndManager& hwnd_mgr,
        windowing::MessageQueue& queue,
        windowing::CocoaBridge& bridge
    );

    /// Set callback for SendMessage dispatch
    void set_wndproc_callback(SendWndProcCallback callback);
    void set_gdi_manager(GdiManager* manager) { m_gdi_manager = manager; }
    /// InvalidateRect for the controls whose class procedure paints (owner-drawn tabs).
    void set_painting_manager(PaintingManager* manager) { m_paint_mgr = manager; }
    /// @param ansi LB_GETTEXT writes the item text in the caller's encoding.
    bool dispatch_owner_draw_list(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                 u64 wParam, u64 lParam, bool force_native,
                                 bool ansi = false);
    void set_guest_call(GuestCall call) { m_guest_call = std::move(call); }

    /// PostQuitMessage -- posts WM_QUIT with exit code
    void post_quit_message(int exit_code);

    /// PostMessageW -- post async message
    /// HWND_BROADCAST (0xFFFF) posts to all top-level windows
    /// NULL HWND posts a thread message
    bool post_message(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    bool post_message(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                      windowing::Point cursor);
    [[nodiscard]] windowing::Point posted_message_cursor() const;

    /// PostThreadMessageW -- post a thread-level message (hwnd=NULL)
    bool post_thread_message(u32 thread_id, u32 msg, u64 wParam, u64 lParam);

    /// The last error PostMessage, PostThreadMessage and SendNotifyMessage
    /// fail @p msg with (Learn: pointer-carrying messages below WM_USER are
    /// synchronous only), or 0 when it may be posted. The table is measured
    /// (post_message_policy.inc, generated from s2msg_queue_probe).
    [[nodiscard]] static u32 async_message_refusal(u32 msg) noexcept;

    /// PostThreadMessage's target check: a live guest thread of this process
    /// (ERROR_INVALID_THREAD_ID otherwise; thread id 0 never is), or a peer
    /// process's advertised primary thread.
    [[nodiscard]] bool thread_accepts_messages(u32 thread_id) const;

    /// GetInputState: new input of @p qs_mask classes queued for @p thread_id.
    [[nodiscard]] bool thread_has_new_input(u32 thread_id, u32 qs_mask) const {
        return m_queue.has_new_input_for_thread(thread_id, m_hwnd_mgr, qs_mask);
    }

    /// Liveness of a guest thread of this process, for PostThreadMessage's
    /// ERROR_INVALID_THREAD_ID. Unset: every thread is assumed alive.
    void set_thread_alive_query(std::function<bool(u32)> query) {
        m_thread_alive = std::move(query);
    }

    /// SendNotifyMessage (Learn): a window of the calling thread gets the
    /// message synchronously; another thread's window gets it queued as a
    /// sent message and the call returns at once. HWND_BROADCAST reaches
    /// every top-level window. False with the last error set on failure.
    bool send_notify_message(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);

    /// SendMessageCallback (Learn): delivered like SendNotifyMessage; then
    /// @p callback (SENDASYNCPROC) gets (hwnd, msg, @p data, result) -- at once
    /// for a window of the calling thread, otherwise when the calling thread
    /// next retrieves messages (GetMessage / PeekMessage). HWND_BROADCAST calls
    /// it once per top-level window. A NULL callback sends without one.
    bool send_message_callback(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                               GuestAddr callback, u64 data, bool is64);

    /// BroadcastSystemMessage(Ex) without BSF_LUID / BSF_RETURNHDESK
    /// (post_message.cpp). @p info is the BSM_* in/out value (nullopt for a
    /// NULL lpInfo); returns the export's long result and sets the last error.
    i32 broadcast_system_message(u32 flags, std::optional<u32>& info, u32 msg, u64 wParam,
                                 u64 lParam);

    /// SendMessageW -- synchronous dispatch to wndproc
    /// Returns the wndproc return value
    u64 send_message(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);

    /// WH_CALLWNDPROC (@p after false) / WH_CALLWNDPROCRET hook dispatch for
    /// a message SendMessage delivers on the receiving thread.
    using CallWndProcHook = std::function<void(windowing::HWND, u32, u64, u64,
                                               bool cross_thread, bool after,
                                               u64 lresult)>;
    void set_call_wndproc_hook(CallWndProcHook hook) {
        m_call_wndproc_hook = std::move(hook);
    }

    /// SendMessageTimeout's delivery: a window owned by another thread is
    /// sent through the timed wait (SMTO_* flags honoured); a same-thread
    /// window is called directly. `status` reports why a 0 came back.
    u64 send_message_timeout(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                             u32 flags, u32 timeout,
                             windowing::MessageQueue::SendWaitStatus& status);
    /// This process's top-level windows (HWND_BROADCAST targets).
    [[nodiscard]] std::vector<windowing::HWND> top_level_windows() const {
        return m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP);
    }
    /// True when a send to `hwnd` crosses to another guest thread's wndproc.
    [[nodiscard]] bool is_cross_thread_wndproc(windowing::HWND hwnd) const;

    /// Dispatch a control message that needs a Marshaler (combobox/listbox
    /// population & queries, button-check, etc.). Used by SendDlgItemMessage so
    /// controls populate the same as via SendMessage. `ansi` selects string
    /// encoding. When `force_native` is set (CallWindowProc chaining to Vitreo's
    /// Def*Proc sentinel), handle even if the control is currently subclassed.
    /// Returns true if handled (and sets the Marshaler's return value).
    bool dispatch_marshaled_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                    u64 wParam, u64 lParam, bool ansi,
                                    bool force_native = false);

    // --- Minimal helpers for thunk-level fallbacks (e.g. WM_SETTEXT/WM_GETTEXT on controls) ---
    [[nodiscard]] u64 wndproc_for(windowing::HWND hwnd) const;
    [[nodiscard]] bool set_control_text(windowing::HWND hwnd, const std::wstring& text);
    [[nodiscard]] std::wstring get_control_text(windowing::HWND hwnd) const;
    [[nodiscard]] windowing::WindowData* window_data(windowing::HWND hwnd);

    void adjust_common_control_size(windowing::HWND hwnd, i32& width, i32& height) const;
    /// A combo box's size rule (control_combobox_geometry.cpp).
    void combobox_adjust_size(windowing::HWND hwnd, i32& height) const;
    bool dispatch_rebar_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);

    /// Access the bridge for listview operations
    windowing::CocoaBridge& bridge() { return m_bridge; }
    /// Moves the keyboard focus to a window, as SetFocus does; a button
    /// takes the focus when clicked (BM_CLICK's WM_LBUTTONDOWN).
    void set_focus_hook(std::function<void(windowing::HWND)> hook) { m_focus_hook = std::move(hook); }
    /// GetFocus of the caller's queue (BM_GETSTATE's BST_FOCUS).
    void set_focus_query(std::function<windowing::HWND()> query) { m_focus_query = std::move(query); }
    /// Reads the message and wParam of the guest MSG a WM_GETDLGCODE lParam
    /// points at; false when it cannot be read.
    void set_dialog_msg_reader(std::function<bool(u64, u32&, u64&)> reader) {
        m_dialog_msg_reader = std::move(reader);
    }
    [[nodiscard]] const GuestCall& guest_call() const { return m_guest_call; }

private:
    /// The receiving-thread half of send_message: control intercepts, then
    /// the window procedure.
    u64 deliver_sent_message(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    CallWndProcHook m_call_wndproc_hook;
    std::function<bool(u32)> m_thread_alive;
    GdiManager* m_gdi_manager = nullptr;
    PaintingManager* m_paint_mgr = nullptr;
    void paint_owner_draw_list(Marshaler& m, windowing::HWND hwnd, u64 supplied_dc = 0);
    /// One owner-drawn LISTBOX message in flight and its per-message
    /// handlers (control_owner_draw_list.cpp).
    struct OwnerDrawListCall;
    windowing::HwndManager& m_hwnd_mgr;
    windowing::MessageQueue& m_queue;
    windowing::CocoaBridge& m_bridge;
    std::function<void(windowing::HWND)> m_focus_hook;
    std::function<windowing::HWND()> m_focus_query;
    std::function<bool(u64, u32&, u64&)> m_dialog_msg_reader;
    /// BM_SETSTATE's BST_PUSHED buttons.
    std::unordered_set<windowing::HWND> m_button_pushed;
    /// Buttons whose class procedure last received WM_SETFOCUS (and no
    /// WM_KILLFOCUS since): BM_GETSTATE's BST_FOCUS (radio_focus_probe).
    std::unordered_set<windowing::HWND> m_button_focused;
    /// Buttons tracking a click (WM_LBUTTONDOWN until WM_LBUTTONUP): the focus
    /// that click takes sends no radio BN_CLICKED, and BM_GETSTATE reports
    /// 0x0060 (radio_focus_probe "bm_click", "lbuttondown_up").
    std::unordered_set<windowing::HWND> m_button_tracking;
    /// Self-drawn command links the pointer is over (WM_MOUSEMOVE until
    /// WM_MOUSELEAVE): drawn hot, BM_GETSTATE's BST_HOT.
    std::unordered_set<windowing::HWND> m_button_hot;
    SendWndProcCallback m_wndproc_callback;
    GuestCall m_guest_call;

    // Protects only control tables. Never held across HWND/Cocoa/guest calls.
    mutable std::mutex m_control_state_mutex;

    /// Button check state tracking (for BM_SETCHECK / BM_GETCHECK)
    std::unordered_map<windowing::HWND, u32> m_button_check_state;

    struct StaticImageState {
        u32 bitmap = 0;
        u32 icon = 0;
    };

    /// Last image handles per static control, tracked by image type.
    std::unordered_map<windowing::HWND, StaticImageState> m_static_image_state;

    struct ProgressState {
        i32 minimum = 0;
        i32 maximum = 100;
        i32 position = 0;
        i32 step = 10;
        u32 bar_color = CLR_DEFAULT_COLOR;  // Learn PBM_GETBARCOLOR: default CLR_DEFAULT
        u32 bk_color = CLR_DEFAULT_COLOR;
        u32 state = PBST_NORMAL;
    };

    /// The common control owns range, position and step state. Cocoa is only
    /// the renderer for that state.
    std::unordered_map<windowing::HWND, ProgressState> m_progress_state;

    /// ReBarWindow32 state (control_rebar.cpp), guarded by m_control_state_mutex.
    struct RebarBand {
        u32 style = 0, fore = 0xFF000000u, back = 0xFF000000u;  // CLR_DEFAULT
        std::u16string text;
        i32 image = -1;
        windowing::HWND child = 0;
        u32 cx_min = 0, cy_min = 0, cx = 0, cy_child = 0, cy_max = 0, cy_integral = 0, cx_ideal = 0;
        u64 bitmap = 0;
        u32 id = 0;
        u64 lparam = 0;
        i32 cx_header = 0;
        bool header_set = false;
        u32 chevron_state = 0;  ///< RBBIM_CHEVRONSTATE (STATE_SYSTEM_*)
    };
    struct RebarModel {
        std::vector<RebarBand> bands;
        u64 image_list = 0, tooltips = 0, palette = 0, font = 0;
        u32 bk_color = 0xFF000000u, text_color = 0xFF000000u;  // CLR_DEFAULT
        u32 scheme_highlight = 0xFF000000u, scheme_shadow = 0xFF000000u;  // COLORSCHEME
        u32 ex_style = 0;
        bool unicode = true;
        bool redraw = true;
        windowing::HWND notify_parent = 0;
        // Mouse: a band drag (RB_BEGINDRAG or the gripper).
        i32 drag_band = -1;
        i32 drag_x = 0, drag_y = 0;
        bool drag_moved = false, drag_user = false;
        i32 pressed_chevron = -1;
        i32 last_height = -1;
    };
    struct RebarRect { i32 left = 0, top = 0, right = 0, bottom = 0; };
    struct RebarBandRect {
        RebarRect band, child, gripper, caption, chevron;
        i32 row = -1;
        bool visible = false, has_chevron = false;
    };
    std::unordered_map<windowing::HWND, RebarModel> m_rebars;
    [[nodiscard]] std::vector<RebarBandRect> rebar_layout(windowing::HWND hwnd, const RebarModel& model,
                                                          i32& height) const;
    void rebar_apply_layout(Marshaler* m, windowing::HWND hwnd, bool notify_height);
    [[nodiscard]] i32 rebar_text_width(const RebarModel& model, const std::u16string& text) const;
    u64 rebar_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 band, bool band_fields);
    void rebar_invalidate(windowing::HWND hwnd);
    void rebar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    void rebar_erase(windowing::HWND hwnd, u64 hdc);
    void rebar_toggle_band(Marshaler& m, windowing::HWND hwnd, i32 band);
    void rebar_drag_move(Marshaler* m, windowing::HWND hwnd, i32 x, i32 y);

    /// State the Button class keeps for BM_SETIMAGE and the comctl32 v6
    /// BCM_* messages (button_control_messages.cpp).
    struct ButtonExtState {
        i32 margin[4]{1, 1, 1, 1};     ///< BCM_SETTEXTMARGIN (probe default 1,1,1,1)
        u64 image_list{0};             ///< BUTTON_IMAGELIST.himl
        i32 image_margin[4]{0, 0, 0, 0};
        u32 image_align{0};
        /// BM_SETIMAGE: one image slot whatever the type (measured,
        /// tools/oracle_probe/button_image_probe64.expected: BM_GETIMAGE
        /// answers it for every wParam).
        u64 image{0};
        u32 image_type{0};             ///< IMAGE_BITMAP / IMAGE_ICON / IMAGE_CURSOR / IMAGE_ENHMETAFILE
        u64 split_glyph{0};            ///< BUTTON_SPLITINFO
        u32 split_style{0x2};          ///< BCSS_STRETCH (probe default)
        i32 split_size[2]{15, 0};      ///< probe default
        bool split_glyph_set{false};
        std::u16string note;           ///< BCM_SETNOTE (command links)
        bool shield{false};
    };
    std::unordered_map<windowing::HWND, ButtonExtState> m_button_ext_state;
    /// The process default activation context names Common Controls 6.0
    /// (the exe manifest): Button windows answer the BCM_* messages.
    bool m_common_controls_v6{false};
    std::function<bool(u64, i32&, i32&)> m_image_list_size_query;
    ImageListServices m_image_list_services;
    std::function<bool(u64, i32&, i32&)> m_icon_size_query;
    std::function<bool(u64, u32&, u32&, std::vector<u8>&)> m_icon_rgba_query;
    std::function<bool(u64, u32&, u32&, std::vector<u8>&)> m_bitmap_rgba_query;

public:
    /// An icon's image as straight-alpha RGBA, top-down, for a native SS_ICON
    /// static to show (STM_SETICON / STM_SETIMAGE IMAGE_ICON). False for a
    /// handle the owner does not know.
    using IconRgbaQuery = std::function<bool(u64 icon, u32& width, u32& height, std::vector<u8>& rgba)>;
    void set_icon_rgba_query(IconRgbaQuery q) { m_icon_rgba_query = std::move(q); }
    /// A GDI bitmap's pixels as top-down straight RGBA, for an SS_BITMAP
    /// static given an HBITMAP that GDI created (CreateDIBitmap,
    /// CreateDIBSection, ...) rather than a loaded resource (Learn
    /// STM_SETIMAGE: lParam is "a handle to the image"). False for a handle
    /// GDI does not know.
    using BitmapRgbaQuery = std::function<bool(u64 bitmap, u32& width, u32& height, std::vector<u8>& rgba)>;
    void set_bitmap_rgba_query(BitmapRgbaQuery q) { m_bitmap_rgba_query = std::move(q); }
    /// Show @p icon in the native image view of static @p hwnd; false when
    /// the icon is unknown or the control has no image view.
    bool show_static_icon(windowing::HWND hwnd, u64 icon);
    /// An SS_BITMAP / SS_ICON static sizes itself to the image it shows
    /// unless SS_CENTERIMAGE or SS_REALSIZECONTROL keep its size
    /// (static_image_layout.hpp).
    void size_static_to_image(windowing::HWND hwnd, i32 image_w, i32 image_h);
    /// Process setup: whether the exe manifest asks for comctl32 v6.
    void set_common_controls_v6(bool v6);
    [[nodiscard]] bool common_controls_v6() const { return m_common_controls_v6; }
    /// A command link's BCM_SETNOTE text and BCM_SETSHIELD state (what its
    /// class procedure draws). False when the button has none recorded.
    bool command_link_extras(windowing::HWND hwnd, std::u16string& note, bool& shield) const;
    /// A check box / radio button the Button class procedure draws itself.
    [[nodiscard]] bool is_self_drawn_check_button(windowing::HWND hwnd) const;
    /// Invalidates such a button after a change to what it shows.
    void invalidate_check_button(windowing::HWND hwnd);
    /// Image sizes BCM_GETIDEALSIZE adds: a comctl32 image list's icon size
    /// and an icon's size. False for a handle the owner does not know.
    using ImageSizeQuery = std::function<bool(u64 handle, i32& width, i32& height)>;
    void set_image_list_services(ImageListServices s) { m_image_list_services = std::move(s); }
    [[nodiscard]] const ImageListServices& image_list_services() const { return m_image_list_services; }
    /// CreateToolbarEx's exact button size (no bitmap clamp; comctl_bars_probe).
    void toolbar_set_exact_button_size(windowing::HWND hwnd, i32 cx, i32 cy);
    /// ToolbarWindow32's class procedure (control_toolbar.cpp).
    /// The msctls_trackbar32 class procedure (control_trackbar.cpp).
    bool dispatch_trackbar_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    void trackbar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    void trackbar_place_buddies(windowing::HWND hwnd);
    bool dispatch_toolbar_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                  u64 lParam);
    /// SysListView32's class procedure (control_listview.cpp), and its header.
    bool dispatch_listview_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    /// GetComboBoxInfo for a ComboBoxEx's "ComboBox" child: its edit and list.
    bool comboex_child_info(Marshaler& m, windowing::HWND combo, GuestAddr info);
    /// ComboBoxEx32's class procedure (control_comboex.cpp).
    bool dispatch_comboex_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                                  bool ansi);
    /// Apply queued AppKit list-view input and present dirty rows for the
    /// calling thread's list views (GetMessage / PeekMessage entry).
    void flush_listviews(Marshaler& m);
    /// Where a control's WM_NOTIFY / WM_COMMAND go: its parent, past any
    /// rebar that hosts it as a band child (control_rebar.cpp).
    [[nodiscard]] windowing::HWND control_notify_target(windowing::HWND hwnd);
    /// A natively presented control was resized (SetWindowPos): lay out
    /// what it contains (control_rebar.cpp).
    void native_control_resized(windowing::HWND hwnd);
    /// WM_PRINTCLIENT / WM_PAINT(hdc) for a natively presented control.
    void print_native_control(windowing::HWND hwnd, u32 hdc);
    void set_image_list_size_query(ImageSizeQuery q) { m_image_list_size_query = std::move(q); }
    void set_icon_size_query(ImageSizeQuery q) { m_icon_size_query = std::move(q); }
    /// Button class messages that need guest memory: BM_SETIMAGE /
    /// BM_GETIMAGE and the comctl32 v6 BCM_* family. Handles a subclassed
    /// control only when @p force_native. button_control_messages.cpp.
    bool dispatch_button_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                 u64 wParam, u64 lParam, bool force_native);

    /// Per-control state for tooltips_class32. The control owns its text,
    /// tracking position and bubble width; the bubble itself is presented
    /// natively by the windowing host.
    struct TooltipState {
        std::wstring text;
        i32 track_x{0};
        i32 track_y{0};
        i32 max_width{-1};     ///< Learn: no maximum width set
        u32 tool_count{0};
        u32 delay_ms{500};
        bool visible{false};
    };
    bool dispatch_tooltip_control(Marshaler& m, windowing::HWND hwnd,
                                  u32 msg, u64 wParam, u64 lParam);
    bool dispatch_tab_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                              u64 wParam, u64 lParam, bool ansi);
    /// SysHeader32 class procedure of a standalone header (control_header.cpp).
    bool dispatch_header_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                 u64 wParam, u64 lParam, bool ansi);
    /// SysTreeView32 class procedure (control_treeview.cpp).
    bool dispatch_treeview_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                   u64 wParam, u64 lParam, bool ansi);
    /// The ComboBox class procedure's geometry: the selection field's window
    /// height, the dropped height, item heights (control_combobox_geometry.cpp).
    bool dispatch_combobox_geometry(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                    u64 wParam, u64 lParam, bool force_native);
    /// The Rich Edit class procedure (RICHEDIT50W, RichEdit20W/A, RICHEDIT;
    /// control_richedit.cpp).
    bool dispatch_richedit_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                   u64 wParam, u64 lParam, bool ansi);
    [[nodiscard]] bool is_richedit_control(windowing::HWND hwnd);
    /// CreateWindowEx / DestroyWindow for a control's own child windows (the
    /// tree view's label-editing Edit).
    using CreateWindowHook = std::function<windowing::HWND(Marshaler*, u32 ex_style, std::wstring_view cls,
                                                           std::wstring_view text, u32 style, i32 x, i32 y,
                                                           i32 cx, i32 cy, windowing::HWND parent, u64 id)>;
    void set_create_window_hook(CreateWindowHook hook) { m_create_window_hook = std::move(hook); }
    void set_destroy_window_hook(std::function<bool(windowing::HWND)> hook) { m_destroy_window_hook = std::move(hook); }
    /// msctls_statusbar32 class procedure (control_statusbar.cpp).
    bool dispatch_statusbar_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                    u64 wParam, u64 lParam, bool ansi);
    /// SetWindowPos for a control that positions itself (the status bar).
    void set_window_pos_hook(std::function<void(windowing::HWND, i32, i32, i32, i32, u32)> hook) {
        m_window_pos_hook = std::move(hook);
    }
    /// TrackMouseEvent(TME_LEAVE) for a control's hover state.
    void set_track_leave_hook(std::function<void(windowing::HWND)> hook) { m_track_leave_hook = std::move(hook); }
    /// SetCapture for a control's tracking loop (NULL releases).
    void set_capture_hook(std::function<void(windowing::HWND)> hook) { m_capture_hook = std::move(hook); }
    /// SetCursor(LoadCursor(NULL, idc)) for a control's WM_SETCURSOR.
    void set_cursor_hook(std::function<void(u32)> hook) { m_cursor_hook = std::move(hook); }
    /// The pointer in screen coordinates (GetCursorPos).
    void set_cursor_query(std::function<windowing::Point()> query) { m_cursor_query = std::move(query); }
    /// SysLink (WC_LINK) class procedure: markup text, LM_* item messages,
    /// keyboard and mouse handling and NM_CLICK / NM_RETURN. Handles a
    /// subclassed control only when @p force_native (CallWindowProc of the
    /// class procedure). control_syslink.cpp.
    bool dispatch_syslink_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                  u64 wParam, u64 lParam, bool ansi,
                                  bool force_native);
    /// PBM_GETRANGE with a PBRANGE* (needs guest memory). The value-only
    /// progress messages live in handle_control_message.
    bool dispatch_progress_range(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                 u64 wParam, u64 lParam, bool force_native);
    /// EDIT class procedure: the Windows-visible text and every EM_* plus
    /// WM_SET/GETTEXT, WM_CUT/COPY/PASTE/CLEAR/UNDO (control_edit.cpp).
    /// Handles a subclassed control only when @p force_native.
    bool dispatch_edit_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                               u64 wParam, u64 lParam, bool ansi,
                               bool force_native);
    using EditClipboardCopy =
        std::function<bool(Marshaler&, windowing::HWND, const std::u16string&)>;
    using EditClipboardText =
        std::function<std::optional<std::u16string>(Marshaler&)>;
    /// The clipboard operations EDIT's WM_COPY / WM_CUT / WM_PASTE run.
    void set_edit_clipboard(EditClipboardCopy copy, EditClipboardText text) {
        m_edit_clipboard_copy = std::move(copy);
        m_edit_clipboard_text = std::move(text);
    }
    /// GetKeyState for the calling thread (SysLink Shift+Tab).
    void set_key_state_provider(std::function<i16(u32)> fn) {
        m_key_state = std::move(fn);
    }
    /// Drop per-control state when @p hwnd is destroyed, so a reused HWND
    /// value never inherits it.
    void control_destroyed(windowing::HWND hwnd);

private:
    /// dispatch_button_control's per-message handlers (button_control_messages.cpp).
    /// Show the Button's BM_SETIMAGE image on the native button.
    void show_button_image(windowing::HWND hwnd);
    [[gnu::always_inline]] bool button_image_message(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                                     u64 wParam, u64 lParam, bool x64);
    [[gnu::always_inline]] bool button_text_margin(Marshaler& m, windowing::HWND hwnd, u32 msg, GuestAddr p);
    [[gnu::always_inline]] bool button_image_list(Marshaler& m, windowing::HWND hwnd, u32 msg, GuestAddr p,
                                                  bool x64);
    [[gnu::always_inline]] bool button_set_shield(Marshaler& m, windowing::HWND hwnd, u64 lParam);
    [[gnu::always_inline]] bool button_split_info(Marshaler& m, windowing::HWND hwnd, u32 msg, GuestAddr p,
                                                  bool x64);
    [[gnu::always_inline]] bool button_note(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                            GuestAddr p, u32 type);
    [[gnu::always_inline]] bool button_ideal_size(Marshaler& m, windowing::HWND hwnd,
                                                  windowing::WindowData* win, u32 type, GuestAddr p);

    std::unordered_map<windowing::HWND, TooltipState> m_tooltip_state;
    /// SysTabControl32 state (control_tab.cpp), guarded by m_control_state_mutex.
    std::unordered_map<windowing::HWND, tab::Model> m_tabs;
    /// SysHeader32 state (control_header.cpp), guarded by m_control_state_mutex.
    std::unordered_map<windowing::HWND, HeaderModel> m_headers;
    std::function<void(windowing::HWND)> m_capture_hook;
    std::function<void(windowing::HWND, i32, i32, i32, i32, u32)> m_window_pos_hook;
    std::function<void(windowing::HWND)> m_track_leave_hook;
    /// msctls_statusbar32 state (control_statusbar.cpp), guarded by m_control_state_mutex.
    std::unordered_map<windowing::HWND, StatusModel> m_statusbars;
    [[nodiscard]] bool is_statusbar_control(windowing::HWND hwnd);
    /// Caller holds m_control_state_mutex.
    StatusModel& statusbar_model(windowing::HWND hwnd);
    [[nodiscard]] i32 statusbar_font_height(u64 font);
    void statusbar_invalidate(windowing::HWND hwnd);
    void statusbar_layout(windowing::HWND hwnd);
    u64 statusbar_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 part, windowing::Point pt,
                         bool with_mouse);
    void statusbar_update_tip(windowing::HWND hwnd, windowing::Point pt);
    void statusbar_hide_tip(windowing::HWND hwnd);
    void statusbar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    std::function<void(u32)> m_cursor_hook;
    std::function<windowing::Point()> m_cursor_query;
    /// SysTreeView32 state (control_treeview.cpp), guarded by m_control_state_mutex.
    std::unordered_map<windowing::HWND, TreeModel> m_treeviews;
    /// ComboBox geometry (control_combobox_geometry.cpp), guarded by
    /// m_control_state_mutex.
    struct ComboGeometry {
        i32 field_item_height = 0;  ///< CB_GETITEMHEIGHT(-1)
        i32 list_item_height = 0;   ///< CB_GETITEMHEIGHT(0)
        i32 list_height = 0;        ///< dropped height minus the field window
        u64 metrics_font = ~0ull;   ///< font the heights were taken from
    };
    mutable std::unordered_map<windowing::HWND, ComboGeometry> m_combo_geometry;
    /// A tree view's label-editing Edit -> the tree view.
    std::unordered_map<windowing::HWND, windowing::HWND> m_treeview_edit_owner;
    CreateWindowHook m_create_window_hook;
    std::function<bool(windowing::HWND)> m_destroy_window_hook;
    /// One SysTreeView32 message in flight (control_treeview.cpp).
    struct TreeViewCall;
    /// Rich edit state (control_richedit.cpp); the map guarded by
    /// m_control_state_mutex, a state used only on its window's thread.
    std::unordered_map<windowing::HWND, std::unique_ptr<RichEditState>> m_richedits;
    /// One rich edit message in flight (control_richedit.cpp).
    struct RichEditCall;
    [[nodiscard]] bool is_treeview_control(windowing::HWND hwnd);
    [[nodiscard]] bool is_header_control(windowing::HWND hwnd);
    /// Caller holds m_control_state_mutex.
    HeaderModel& header_model(windowing::HWND hwnd);
    [[nodiscard]] i32 header_font_height(windowing::HWND hwnd, u64 font);
    void header_invalidate(windowing::HWND hwnd);
    u64 header_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 item, i32 button, GuestAddr pitem);
    u64 header_item_notify(Marshaler& m, windowing::HWND hwnd, i32 wide_code, i32 item, i32 button,
                           u32 mask, i32 width, i32 order);
    bool header_change_width(Marshaler& m, windowing::HWND hwnd, i32 item, i32 width);
    void header_release(Marshaler& m, windowing::HWND hwnd);
    u64 header_custom_draw(Marshaler& m, windowing::HWND hwnd, u32 stage, u64 hdc,
                           const windowing::Rect& rc, u64 spec, u32 state, u64 lparam);
    void header_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc, const windowing::Rect& paint);
    void header_draw_item(Marshaler& m, windowing::HWND hwnd, u32 dc, const windowing::Rect& rc,
                          const HeaderItem& item, u32 state, u64 image_list, i32 margin);
    bool header_read_item(Marshaler& m, GuestAddr p, bool ansi, bool insert, HeaderItem& it,
                          u32& mask, std::optional<i32>& order);
    void header_get_dispinfo(Marshaler& m, windowing::HWND hwnd, i32 index, i32 cch,
                             std::u16string& text, bool& keep);
    [[nodiscard]] i32 ansi_or_wide(windowing::HWND hwnd, i32 wide_code);
    [[nodiscard]] bool is_tab_control(windowing::HWND hwnd);
    [[nodiscard]] tab::FontMetrics tab_font_metrics(windowing::HWND hwnd);
    [[nodiscard]] i32 tab_text_width(windowing::HWND hwnd, const std::u16string& text);
    void tab_relayout(windowing::HWND hwnd, tab::Model& model, bool full);
    /// The control's state, created on first use. Caller holds m_control_state_mutex.
    tab::Model& tab_model(Marshaler* m, windowing::HWND hwnd);
    void tab_invalidate(windowing::HWND hwnd);
    u64 tab_notify(Marshaler& m, windowing::HWND hwnd, i32 code, u32 vkey = 0, u32 key_flags = 0);
    void tab_select_notify(Marshaler& m, windowing::HWND hwnd, i32 index);
    void tab_focus_notify(Marshaler& m, windowing::HWND hwnd, i32 index);
    void tab_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    void tab_paint_owner(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    void tab_paint_stock(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    void tab_erase(windowing::HWND hwnd, u64 hdc);
    void tab_print_children(Marshaler& m, windowing::HWND hwnd, u64 hdc, u32 flags);
    void tab_update_hover(Marshaler& m, windowing::HWND hwnd, windowing::Point pt);
    void tab_hide_tip(windowing::HWND hwnd);
    void tab_resized(windowing::HWND hwnd);

    /// ToolbarWindow32 state (control_toolbar.cpp), guarded by m_control_state_mutex.
    std::unordered_map<windowing::HWND, ToolbarModel> m_toolbars;
    /// SysListView32 state (control_listview.cpp), guarded by m_control_state_mutex.
    std::unordered_map<windowing::HWND, ListViewModel> m_listviews;
    std::unordered_map<windowing::HWND, std::unordered_map<i32, ListViewItem>> m_listview_owner_rows;
    std::unordered_map<windowing::HWND, std::unordered_set<i32>> m_listview_images_sent;
    std::unordered_set<windowing::HWND> m_listview_selection_dirty;
    std::unordered_map<windowing::HWND, windowing::HWND> m_listview_header_owner;
    /// The host's record of the latest right click on a list view (row and
    /// column under it, client point), kept until the WM_RBUTTONDOWN it
    /// belongs to reaches the class procedure.
    std::unordered_map<windowing::HWND, windowing::CocoaBridge::ListViewEvent> m_listview_pending_rclick;
    /// The class procedure's right click: NM_RCLICK, then WM_CONTEXTMENU when
    /// the parent leaves NM_RCLICK unhandled.
    void listview_right_click(Marshaler& m, windowing::HWND hwnd,
                              const windowing::CocoaBridge::ListViewEvent& e);
    u64 listview_notify(Marshaler& m, windowing::HWND hwnd, GuestAddr nm, i32 code);
    u64 listview_notify_item(Marshaler& m, windowing::HWND hwnd, i32 code, i32 item, i32 subitem,
                             u32 new_state, u32 old_state, u32 changed, i32 x, i32 y, u64 lparam,
                             u32 key_flags);
    bool listview_change_state(Marshaler& m, windowing::HWND hwnd, i32 index, u32 state, u32 mask);
    void listview_resolve_rows(Marshaler& m, windowing::HWND hwnd, i32 first, i32 last);
    void present_listview(Marshaler& m, windowing::HWND hwnd);
    void listview_apply_event(Marshaler& m, windowing::HWND hwnd,
                              const windowing::CocoaBridge::ListViewEvent& e);
    void listview_send_to_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    /// Wake the list view's owner thread after a change sent from another thread.
    void listview_wake_owner(windowing::HWND hwnd);
    static i32 subitem_of_locked(const ListViewModel& model, i32 column);
    i32 listview_text_width(windowing::HWND hwnd, const std::u16string& text);
    i32 listview_ask_text(Marshaler& m, windowing::HWND hwnd, i32 item, i32 sub, GuestAddr buf, i32 cch,
                          bool wide);
    bool dispatch_listview_header(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    /// ComboBoxEx32 state (control_comboex.cpp), guarded by m_control_state_mutex.
    std::unordered_map<windowing::HWND, ComboExModel> m_comboexes;
    std::unordered_map<windowing::HWND, windowing::HWND> m_comboex_edit_owner;
    bool is_comboex(windowing::HWND hwnd);
    void comboex_created(windowing::HWND hwnd);
    void comboex_command(windowing::HWND hwnd, u32 code);
    u64 comboex_notify_item(Marshaler& m, windowing::HWND hwnd, i32 code, i32 index);
    void present_comboex(windowing::HWND hwnd);
    void comboex_resolve(Marshaler& m, windowing::HWND hwnd);
    std::unordered_map<windowing::HWND, windowing::HWND> m_comboex_combo_owner;
    void comboex_select(Marshaler& m, windowing::HWND hwnd, i32 index, bool notify);
    void sync_comboex_edit(windowing::HWND hwnd);
    void comboex_apply_event(Marshaler& m, windowing::HWND hwnd, const windowing::CocoaBridge::ComboExEvent& e);
    void flush_comboexes(Marshaler& m, u32 tid);
    /// ToolbarWindow32 class procedure pieces (control_toolbar.cpp). The
    /// model accessor needs m_control_state_mutex held.
    ToolbarModel& toolbar_model(windowing::HWND hwnd);
    void toolbar_invalidate(windowing::HWND hwnd);
    [[nodiscard]] windowing::HWND toolbar_target(windowing::HWND hwnd);
    u64 toolbar_send_notify(Marshaler& m, windowing::HWND hwnd, i32 code, GuestAddr nm);
    u64 toolbar_mouse_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 index, windowing::Point pt);
    u64 toolbar_custom_draw(Marshaler& m, windowing::HWND hwnd, u32 stage, u64 hdc, const ToolbarRect& rc,
                            u64 spec, u32 state, u64 lparam, ToolbarCdColors* colors);
    bool toolbar_set_hot(Marshaler& m, windowing::HWND hwnd, i32 index, u32 flags);
    void toolbar_activate(Marshaler& m, windowing::HWND hwnd, i32 index);
    u32 toolbar_dropdown(Marshaler& m, windowing::HWND hwnd, i32 index);
    void toolbar_release(Marshaler& m, windowing::HWND hwnd);
    void toolbar_update_tip(Marshaler& m, windowing::HWND hwnd, i32 index);
    void toolbar_hide_tip(windowing::HWND hwnd);
    void toolbar_erase(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    void toolbar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc);
    i32 toolbar_callback_image(Marshaler& m, windowing::HWND hwnd, i32 index);
    bool toolbar_input(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    void toolbar_resize_to_parent(windowing::HWND hwnd);
    [[nodiscard]] ToolbarLayout toolbar_layout_for(windowing::HWND hwnd, const ToolbarModel& model);
    i32 toolbar_add_bitmap(Marshaler& m, windowing::HWND hwnd, ToolbarModel& model, u32 count,
                           u64 instance, u64 id);
    bool toolbar_read_buttons(Marshaler& m, const ToolbarModel& model, GuestAddr at, u32 count,
                              bool wide_text, std::vector<ToolbarButtonModel>& out);

    struct SysLinkState {
        std::wstring markup;               ///< WM_GETTEXT returns the markup.
        windowing::syslink::Markup parsed; ///< Display text, items, id/url.
        std::vector<u32> states;           ///< LIS_* per item.
        i32 pressed = -1;                  ///< Item under WM_LBUTTONDOWN.
    };
    std::unordered_map<windowing::HWND, SysLinkState> m_syslink_state;

public:
    /// One EDIT control's Windows-visible state (control_edit.cpp).
    struct EditState {
        std::u16string text;        ///< Windows-visible text (CRLF line breaks)
        std::u16string shown;       ///< display string last given to the view
        u32 anchor = 0;             ///< EM_SETSEL start side
        u32 caret = 0;              ///< EM_SETSEL end side (the caret)
        bool modified = false;
        bool can_undo = false;
        std::u16string undo_text;   ///< text EM_UNDO restores
        u32 undo_start = 0;         ///< selection EM_UNDO leaves: start..+len
        u32 undo_len = 0;
        u32 redo_len = 0;           ///< length to select after the next undo
        u32 limit = 30000;          ///< edit_messages_probe "limit=30000"
        u16 password_char = 0;
        i32 left_margin = 0;
        i32 right_margin = 0;
        std::u16string cue;
        bool has_cue = false;
        bool fmtlines = false;
        u64 wordbreak_proc = 0;
        u32 ex_style = 0;
        u32 end_of_line = 0;
        bool initialized = false;
    };

private:
    /// One EDIT message in flight and its per-message handlers (control_edit.cpp).
    struct EditCall;
    std::unordered_map<windowing::HWND, EditState> m_edit_state;
    EditClipboardCopy m_edit_clipboard_copy;
    EditClipboardText m_edit_clipboard_text;
    std::function<i16(u32)> m_key_state;

    /// Handle common control messages (e.g., progress bar)
    /// @return true if handled, false to dispatch to wndproc
    bool handle_control_message(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, u64& result);
    /// Phases of handle_control_message (handle_control_message_intercept_common.cpp).
    [[gnu::always_inline]] bool control_progress_v6(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, u64& result);
    [[gnu::always_inline]] bool control_button_set_check(windowing::HWND hwnd, u64 wParam, u64& result);
    [[gnu::always_inline]] bool control_button_get_check(windowing::HWND hwnd, u64& result);
    [[gnu::always_inline]] bool control_button_get_state(windowing::HWND hwnd, u64& result);
    bool control_button_click(windowing::HWND hwnd, u64& result);
    /// WM_SETFOCUS / WM_KILLFOCUS through the Button class procedure.
    bool control_button_focus(windowing::HWND hwnd, bool gained, u64& result);
    /// The Button class procedure's WM_LBUTTONDOWN / WM_LBUTTONDBLCLK /
    /// WM_MOUSEMOVE / WM_LBUTTONUP / WM_CAPTURECHANGED.
    bool control_button_mouse(windowing::HWND hwnd, u32 msg, u64 lParam, u64& result);
    void button_auto_check(windowing::HWND hwnd);
    void button_cancel_tracking(windowing::HWND hwnd, bool release_capture);
    /// control_dialog_codes.cpp: WM_GETDLGCODE, BM_SETSTYLE, BM_SETSTATE.
    bool control_get_dlg_code(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result);
    bool control_button_set_style(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result);
    bool control_button_set_state(windowing::HWND hwnd, u64 wParam, u64& result);
    [[nodiscard]] u32 button_state_flags(windowing::HWND hwnd) const;
public:
    /// The predefined EDIT / BUTTON class procedures' handling of the keys
    /// a natively hosted control leaves to Win32 (dialog_keyboard_probe K/R):
    /// a multiline edit's Tab (WM_NEXTDLGCTL in a dialog, Ctrl+Tab types a
    /// tab), Enter (types CR LF with ES_WANTRETURN or outside a dialog,
    /// otherwise focuses the default button and posts it the Enter) and Esc
    /// (posts WM_CLOSE to the dialog); a button's Space press and release
    /// (BM_SETSTATE, the auto check, BN_CLICKED).
    bool dispatch_dialog_keys(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                              u64 lParam, bool force_native);
    /// Type @p text into a native EDIT as its WM_CHAR would.
    bool edit_insert_typed_text(Marshaler& m, windowing::HWND hwnd, std::u16string text);
private:
    [[gnu::always_inline]] bool control_static_set_icon(windowing::HWND hwnd, u64 wParam, u64& result);
    [[gnu::always_inline]] bool control_static_set_image(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result);
    [[gnu::always_inline]] bool control_static_get_image(windowing::HWND hwnd, u64 wParam, u64& result);
    [[gnu::always_inline]] bool control_progress_set_range(windowing::HWND hwnd, u64 lParam, u64& result);
    [[gnu::always_inline]] bool control_progress_set_range32(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result);
    [[gnu::always_inline]] bool control_progress_set_pos(windowing::HWND hwnd, u64 wParam, u64& result);
    [[gnu::always_inline]] bool control_progress_set_marquee(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result);
    [[gnu::always_inline]] bool control_progress_delta_pos(windowing::HWND hwnd, u64 wParam, u64& result);
    [[gnu::always_inline]] bool control_progress_set_step(windowing::HWND hwnd, u64 wParam, u64& result);
    [[gnu::always_inline]] bool control_progress_step_it(windowing::HWND hwnd, u64& result);
    [[gnu::always_inline]] bool control_set_font(windowing::HWND hwnd, u64 wParam, u64& result);
    [[gnu::always_inline]] bool control_edit_set_limit_text(windowing::HWND hwnd, u64 wParam, u64& result);
};

// Thunks
void impl_PostQuitMessage(Marshaler& m, MessageSendManager& msm);
void impl_PostMessageW(Marshaler& m, MessageSendManager& msm);
void impl_PostThreadMessageW(Marshaler& m, MessageSendManager& msm);
void impl_SendNotifyMessageW(Marshaler& m, MessageSendManager& msm);
void impl_SendMessageW(Marshaler& m, MessageSendManager& msm);
void impl_SendMessageA(Marshaler& m, MessageSendManager& msm);
void impl_SendMessageTimeoutW(Marshaler& m, MessageSendManager& msm);

[[nodiscard]] DllExports make_message_send_exports(MessageSendManager& msm);

} // namespace vitreo::winapi::user32
