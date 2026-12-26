// SPDX-License-Identifier: LGPL-2.1-only

/// @file touch_pointer_frames.cpp
/// @brief Touch-era user32 queries: pointer frames (GetPointerFrameTouchInfo,
///        GetPointerFrameTouchInfoHistory, SkipPointerFrameMessages), gesture
///        information handles (GetGestureInfo, CloseGestureInfoHandle),
///        synthetic pointer devices (CreateSyntheticPointerDevice,
///        InjectSyntheticPointerInput, DestroySyntheticPointerDevice), touch
///        hit testing (EvaluateProximityToRect / ToPolygon) and screen
///        auto-rotation (GetAutoRotationState, Set/GetDisplayAutoRotation-
///        Preferences).
///
/// Contract: the Microsoft Learn page of each function; constants from the
/// 10.0.26100.0 WinUser.h (PT_*, POINTER_FEEDBACK_*, MAX_TOUCH_COUNT, AR_*,
/// ORIENTATION_PREFERENCE_*). What Learn leaves open was measured on Windows
/// 11 by tools/oracle_probe/wine_staples_batch2_probe.c ("-- gesture /
/// synthetic pointer", "-- pointer frame", "-- EvaluateProximity", "-- auto
/// rotation"; .expected, x86 = x64 unless noted).
///
/// Vitreo's pointer input is the mouse (mouse_in_pointer.hpp): there is no
/// touch digitizer and no gesture engine, so no PT_TOUCH pointer, touch frame
/// or WM_GESTURE handle ever exists -- exactly a Windows machine without a
/// touch screen. A Mac has no screen-orientation sensor either.

#include "winapi/user32/registration/registration_parts.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/user32/messages/mouse_in_pointer.hpp"
#include "winapi/user32/input/touch_hit_testing.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace {

constexpr u32 ERROR_DATATYPE_MISMATCH = 1629;
constexpr u32 ERROR_BAD_ARGUMENTS = 160;

// -------------------------------------------------------------- pointer frames

/// The pointer a frame query names: the calling thread's most recently
/// retrieved pointer message. Measured: outside a pointer message (and for
/// an unknown id) the frame queries are ERROR_INVALID_PARAMETER; Learn: a
/// pointer that is not PT_TOUCH is ERROR_DATATYPE_MISMATCH -- the mouse, the
/// only pointer Vitreo delivers.
u32 touch_frame_error(u32 pointer_id) {
    mouse_in_pointer::PointerInfo info{};
    const u32 error = mouse_in_pointer::pointer_info(ThreadManager::get_current_thread_id_static(),
                                                     pointer_id, info);
    if (error != 0) return error_codes::ERROR_INVALID_PARAMETER;
    return ERROR_DATATYPE_MISMATCH;
}

// BOOL GetPointerFrameTouchInfo(UINT32 pointerId, UINT32* pointerCount,
//                               POINTER_TOUCH_INFO* touchInfo)
void user32_GetPointerFrameTouchInfo(Marshaler& m) {
    const u32 id = m.arg32(0);
    (void)m.arg_ptr(1);
    (void)m.arg_ptr(2);
    set_last_error(touch_frame_error(id));
    m.set_return(0u);
}

// BOOL GetPointerFrameTouchInfoHistory(UINT32 pointerId, UINT32* entriesCount,
//     UINT32* pointerCount, POINTER_TOUCH_INFO* touchInfo)
void user32_GetPointerFrameTouchInfoHistory(Marshaler& m) {
    const u32 id = m.arg32(0);
    set_last_error(touch_frame_error(id));
    m.set_return(0u);
}

// BOOL SkipPointerFrameMessages(UINT32 pointerId). Measured: without a
// pointer message being processed, ERROR_ACCESS_DENIED (the thread owns no
// frame to skip) for any id. Learn: a frame with no other pointers succeeds
// with no action -- the mouse pointer's frames hold only the mouse.
void user32_SkipPointerFrameMessages(Marshaler& m) {
    const u32 id = m.arg32(0);
    mouse_in_pointer::PointerInfo info{};
    if (mouse_in_pointer::pointer_info(ThreadManager::get_current_thread_id_static(), id, info) != 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

// -------------------------------------------------------------- gestures

// BOOL GetGestureInfo(HGESTUREINFO, PGESTUREINFO). Measured: a NULL
// structure or a cbSize other than sizeof(GESTUREINFO) (48 x86 / 56 x64) is
// ERROR_INVALID_PARAMETER, checked before the handle; an unknown handle is
// ERROR_INVALID_HANDLE. Vitreo sends no WM_GESTURE, so no handle is known.
void user32_GetGestureInfo(Marshaler& m) {
    (void)m.arg(0);
    const GuestAddr info = m.arg_ptr(1);
    const u32 expected = m.cpu_is_64bit() ? 56u : 48u;
    if (info == 0 || m.read_u32(info).value_or(0) != expected) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0u);
}

// BOOL CloseGestureInfoHandle(HGESTUREINFO). Measured: NULL is FALSE with
// the last error untouched, any other unknown handle ERROR_INVALID_HANDLE.
void user32_CloseGestureInfoHandle(Marshaler& m) {
    if (m.arg(0) != 0) set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0u);
}

// -------------------------------------------------------------- synthetic pointers

struct SyntheticDevices {
    std::mutex mutex;
    std::set<u64> live;
    std::vector<std::pair<u64, u32>> types;  ///< handle, PT_*
    u64 next = 0x5D0001;
};
SyntheticDevices& devices() {
    static SyntheticDevices d;
    return d;
}

constexpr u32 PT_TOUCH = 2, PT_PEN = 3;
constexpr u32 MAX_TOUCH_COUNT = 256;

// HSYNTHETICPOINTERDEVICE CreateSyntheticPointerDevice(POINTER_INPUT_TYPE,
//     ULONG maxCount, POINTER_FEEDBACK_MODE). Learn: PT_TOUCH with 1 ..
// MAX_TOUCH_COUNT contacts or PT_PEN with exactly 1; measured: anything else,
// and a mode other than POINTER_FEEDBACK_DEFAULT / INDIRECT / NONE (1..3),
// is NULL with ERROR_INVALID_PARAMETER.
void user32_CreateSyntheticPointerDevice(Marshaler& m) {
    const u32 type = m.arg32(0);
    const u32 count = m.arg32(1);
    const u32 mode = m.arg32(2);
    const bool ok = ((type == PT_TOUCH && count >= 1 && count <= MAX_TOUCH_COUNT) ||
                     (type == PT_PEN && count == 1)) &&
                    mode >= 1 && mode <= 3;
    if (!ok) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    auto& d = devices();
    std::lock_guard lock(d.mutex);
    const u64 handle = d.next++;
    d.live.insert(handle);
    d.types.emplace_back(handle, type);
    m.set_return(handle);
}

// void DestroySyntheticPointerDevice(HSYNTHETICPOINTERDEVICE)
void user32_DestroySyntheticPointerDevice(Marshaler& m) {
    auto& d = devices();
    std::lock_guard lock(d.mutex);
    const u64 handle = m.arg(0);
    d.live.erase(handle);
    std::erase_if(d.types, [handle](const auto& e) { return e.first == handle; });
    m.set_return(0u);
}

// BOOL InjectSyntheticPointerInput(HSYNTHETICPOINTERDEVICE,
//     const POINTER_TYPE_INFO*, UINT32 count). Measured: a NULL device or a
// count of 0 is ERROR_INVALID_PARAMETER, an unknown device
// ERROR_INVALID_HANDLE, a NULL array or an entry whose type is not the
// device's ERROR_ACCESS_DENIED. Delivering injected touch or pen contacts
// needs a touch/pen pointer source Vitreo's input does not have: valid input
// fails loudly with ERROR_NOT_SUPPORTED.
void user32_InjectSyntheticPointerInput(Marshaler& m) {
    const u64 device = m.arg(0);
    const GuestAddr info = m.arg_ptr(1);
    const u32 count = m.arg32(2);
    u32 type = 0;
    {
        auto& d = devices();
        std::lock_guard lock(d.mutex);
        if (device != 0 && !d.live.contains(device)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0u);
            return;
        }
        for (const auto& [h, t] : d.types)
            if (h == device) type = t;
    }
    if (device == 0 || count == 0 || count > (type == PT_PEN ? 1u : MAX_TOUCH_COUNT)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    if (info == 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0u);
        return;
    }
    // POINTER_TYPE_INFO: POINTER_INPUT_TYPE type, then the touch/pen union
    // (8-byte aligned on x64).
    const u32 stride = m.cpu_is_64bit() ? 152u : 144u;
    for (u32 i = 0; i < count; ++i) {
        if (m.read_u32(info + i * stride).value_or(0) != type) {
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            m.set_return(0u);
            return;
        }
    }
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!reported.test_and_set()) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!InjectSyntheticPointerInput: injected "
                             "touch/pen contacts (no touch or pen pointer source)\n");
    }
    set_last_error(error_codes::ERROR_NOT_SUPPORTED);
    m.set_return(0u);
}

// -------------------------------------------------------------- touch hit testing

bool read_rect(Marshaler& m, GuestAddr at, touch_hit::Rect& r) {
    const auto l = m.read_u32(at), t = m.read_u32(at + 4), rr = m.read_u32(at + 8), b = m.read_u32(at + 12);
    if (l.is_err() || t.is_err() || rr.is_err() || b.is_err()) return false;
    r = {static_cast<i32>(l.value()), static_cast<i32>(t.value()), static_cast<i32>(rr.value()),
         static_cast<i32>(b.value())};
    return true;
}

/// TOUCH_HIT_TESTING_INPUT: pointerId, POINT point (4), RECT boundingBox
/// (12), RECT nonOccludedBoundingBox (28), orientation (44).
bool read_input(Marshaler& m, GuestAddr at, touch_hit::Input& in) {
    const auto x = m.read_u32(at + 4), y = m.read_u32(at + 8);
    if (x.is_err() || y.is_err()) return false;
    in.point = {static_cast<i32>(x.value()), static_cast<i32>(y.value())};
    return read_rect(m, at + 12, in.box) && read_rect(m, at + 28, in.non_occluded);
}

/// TOUCH_HIT_TESTING_PROXIMITY_EVALUATION: UINT16 score, POINT adjustedPoint (4).
void write_evaluation(Marshaler& m, GuestAddr at, const touch_hit::Evaluation& e) {
    (void)m.write_u16(at, e.score);
    if (e.point_written) {
        (void)m.write_u32(at + 4, static_cast<u32>(e.adjusted.x));
        (void)m.write_u32(at + 8, static_cast<u32>(e.adjusted.y));
    }
}

// BOOL EvaluateProximityToRect(const RECT*, const TOUCH_HIT_TESTING_INPUT*,
//     TOUCH_HIT_TESTING_PROXIMITY_EVALUATION*)
void user32_EvaluateProximityToRect(Marshaler& m) {
    const GuestAddr rect = m.arg_ptr(0), input = m.arg_ptr(1), out = m.arg_ptr(2);
    touch_hit::Rect control{};
    touch_hit::Input in{};
    if (rect == 0 || input == 0 || out == 0 || !read_rect(m, rect, control) || !read_input(m, input, in)) {
        set_last_error(ERROR_BAD_ARGUMENTS);
        m.set_return(0u);
        return;
    }
    const auto e = touch_hit::evaluate_rect(control, in);
    if (!e) {
        set_last_error(ERROR_BAD_ARGUMENTS);
        m.set_return(0u);
        return;
    }
    write_evaluation(m, out, *e);
    m.set_return(1u);
}

// BOOL EvaluateProximityToPolygon(UINT32 numVertices, const POINT*,
//     const TOUCH_HIT_TESTING_INPUT*, TOUCH_HIT_TESTING_PROXIMITY_EVALUATION*)
void user32_EvaluateProximityToPolygon(Marshaler& m) {
    const u32 n = m.arg32(0);
    const GuestAddr poly = m.arg_ptr(1), input = m.arg_ptr(2), out = m.arg_ptr(3);
    touch_hit::Input in{};
    if (n < 3 || n > 0x10000 || poly == 0 || input == 0 || out == 0 || !read_input(m, input, in)) {
        set_last_error(ERROR_BAD_ARGUMENTS);
        m.set_return(0u);
        return;
    }
    std::vector<touch_hit::Point> pts(n);
    for (u32 i = 0; i < n; ++i) {
        const auto x = m.read_u32(poly + i * 8), y = m.read_u32(poly + i * 8 + 4);
        if (x.is_err() || y.is_err()) {
            set_last_error(ERROR_BAD_ARGUMENTS);
            m.set_return(0u);
            return;
        }
        pts[i] = {static_cast<i32>(x.value()), static_cast<i32>(y.value())};
    }
    const auto e = touch_hit::evaluate_polygon(pts, in);
    if (!e) {
        set_last_error(ERROR_BAD_ARGUMENTS);
        m.set_return(0u);
        return;
    }
    write_evaluation(m, out, *e);
    m.set_return(1u);
}

// -------------------------------------------------------------- auto-rotation

constexpr u32 AR_NOSENSOR = 0x10;
std::atomic<u32> g_orientation_preference{0};  // ORIENTATION_PREFERENCE_NONE

// BOOL GetAutoRotationState(PAR_STATE). No orientation sensor: AR_NOSENSOR
// (Windows on a desktop without one: AR_NOSENSOR, plus AR_REMOTESESSION in a
// remote session). NULL is ERROR_INVALID_PARAMETER (measured).
void user32_GetAutoRotationState(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0 || m.write_u32(out, AR_NOSENSOR).is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

// BOOL SetDisplayAutoRotationPreferences(ORIENTATION_PREFERENCE): the
// process's preference, any combination of the four orientations (0 .. 0xF);
// other bits are ERROR_INVALID_PARAMETER with the preference unchanged
// (measured). It is honoured by the absence of auto-rotation: nothing ever
// rotates the screen under the process.
void user32_SetDisplayAutoRotationPreferences(Marshaler& m) {
    const u32 value = m.arg32(0);
    if ((value & ~0xFu) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    g_orientation_preference.store(value);
    m.set_return(1u);
}

// BOOL GetDisplayAutoRotationPreferences(ORIENTATION_PREFERENCE*)
void user32_GetDisplayAutoRotationPreferences(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0 || m.write_u32(out, g_orientation_preference.load()).is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

constexpr ExportRow<void> kTouchPointerExports[] = {
    row<void, user32_GetPointerFrameTouchInfo>("GetPointerFrameTouchInfo", 0, 12),
    row<void, user32_GetPointerFrameTouchInfoHistory>("GetPointerFrameTouchInfoHistory", 0, 16),
    row<void, user32_SkipPointerFrameMessages>("SkipPointerFrameMessages", 0, 4),
    row<void, user32_GetGestureInfo>("GetGestureInfo", 0, 8),
    row<void, user32_CloseGestureInfoHandle>("CloseGestureInfoHandle", 0, 4),
    row<void, user32_CreateSyntheticPointerDevice>("CreateSyntheticPointerDevice", 0, 12),
    row<void, user32_DestroySyntheticPointerDevice>("DestroySyntheticPointerDevice", 0, 4),
    row<void, user32_InjectSyntheticPointerInput>("InjectSyntheticPointerInput", 0, 12),
    row<void, user32_EvaluateProximityToRect>("EvaluateProximityToRect", 0, 12),
    row<void, user32_EvaluateProximityToPolygon>("EvaluateProximityToPolygon", 0, 16),
    row<void, user32_GetAutoRotationState>("GetAutoRotationState", 0, 4),
    row<void, user32_SetDisplayAutoRotationPreferences>("SetDisplayAutoRotationPreferences", 0, 4),
    row<void, user32_GetDisplayAutoRotationPreferences>("GetDisplayAutoRotationPreferences", 0, 4),
};

}  // namespace

namespace touch_hit {

namespace {
constexpr u16 kScoreBase = 20;       // measured: score = 20 + Manhattan distance
constexpr u16 kScoreDisjoint = 4094;  // contact area misses the control
constexpr u16 kScoreEmpty = 4095;     // the control has no area
i32 clamp(i32 v, i32 lo, i32 hi) { return v < lo ? lo : (v > hi ? hi : v); }
bool point_in(const Rect& r, Point p) {  // inclusive on every edge
    return p.x >= r.left && p.x <= r.right && p.y >= r.top && p.y <= r.bottom;
}
bool box_meets(const Rect& control, const Rect& box) {
    return box.left < control.right && box.right >= control.left && box.top < control.bottom &&
           box.bottom >= control.top;
}
}  // namespace

std::optional<Evaluation> evaluate_rect(const Rect& control, const Input& in) {
    // Measured (epr_*): the touch point must lie in the non-occluded
    // contact box, else ERROR_BAD_ARGUMENTS; a control without area scores
    // 4095 and leaves adjustedPoint alone; a contact box that does not meet
    // the control scores 4094 (adjustedPoint = the touch point); a touch
    // point inside the control (right/bottom exclusive) scores 0 and is kept
    // ("Inclusion"); otherwise the point moves to the nearest pixel of the
    // control and the score is 20 plus the Manhattan distance moved.
    if (!point_in(in.non_occluded, in.point)) return std::nullopt;
    Evaluation e;
    if (control.right == control.left || control.bottom == control.top) {
        e.score = kScoreEmpty;
        e.point_written = false;
        return e;
    }
    e.adjusted = in.point;
    if (!box_meets(control, in.box)) {
        e.score = kScoreDisjoint;
        return e;
    }
    const Point p{clamp(in.point.x, control.left, control.right - 1),
                  clamp(in.point.y, control.top, control.bottom - 1)};
    const i32 d = std::abs(p.x - in.point.x) + std::abs(p.y - in.point.y);
    e.score = d == 0 ? 0 : static_cast<u16>(std::min<i32>(kScoreBase + d, kScoreDisjoint - 1));
    e.adjusted = p;
    return e;
}

std::optional<Evaluation> evaluate_polygon(const std::vector<Point>& poly, const Input& in) {
    // Measured (epp_*): as for a rectangle, with the polygon's bounding box
    // deciding whether the contact box meets it; a touch point inside the
    // polygon scores 0; otherwise the nearest point of the outline, moved one
    // pixel toward the polygon's centroid on each axis, with the score 20
    // plus the Manhattan distance from the touch point to the outline.
    if (!point_in(in.non_occluded, in.point)) return std::nullopt;
    Rect bounds{poly[0].x, poly[0].y, poly[0].x, poly[0].y};
    double cx = 0, cy = 0;
    for (const auto& p : poly) {
        bounds.left = std::min(bounds.left, p.x);
        bounds.top = std::min(bounds.top, p.y);
        bounds.right = std::max(bounds.right, p.x);
        bounds.bottom = std::max(bounds.bottom, p.y);
        cx += p.x;
        cy += p.y;
    }
    cx /= static_cast<double>(poly.size());
    cy /= static_cast<double>(poly.size());
    Evaluation e;
    if (bounds.right == bounds.left || bounds.bottom == bounds.top) {
        e.score = kScoreEmpty;
        e.point_written = false;
        return e;
    }
    e.adjusted = in.point;
    const Rect meet{bounds.left, bounds.top, bounds.right + 1, bounds.bottom + 1};
    if (!box_meets(meet, in.box)) {
        e.score = kScoreDisjoint;
        return e;
    }
    // Even-odd point-in-polygon.
    bool inside = false;
    for (usize i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const auto& a = poly[i];
        const auto& b = poly[j];
        if ((a.y > in.point.y) != (b.y > in.point.y)) {
            const double x = a.x + static_cast<double>(in.point.y - a.y) * (b.x - a.x) / (b.y - a.y);
            if (in.point.x < x) inside = !inside;
        }
    }
    if (inside) {
        e.score = 0;
        return e;
    }
    double best = 1e300;
    Point nearest = poly[0];
    for (usize i = 0; i < poly.size(); ++i) {
        const auto& a = poly[i];
        const auto& b = poly[(i + 1) % poly.size()];
        const double vx = b.x - a.x, vy = b.y - a.y;
        const double len = vx * vx + vy * vy;
        double t = len == 0 ? 0 : ((in.point.x - a.x) * vx + (in.point.y - a.y) * vy) / len;
        t = std::clamp(t, 0.0, 1.0);
        const double qx = a.x + t * vx, qy = a.y + t * vy;
        const double d2 = (qx - in.point.x) * (qx - in.point.x) + (qy - in.point.y) * (qy - in.point.y);
        if (d2 < best) {
            best = d2;
            nearest = {static_cast<i32>(std::lround(qx)), static_cast<i32>(std::lround(qy))};
        }
    }
    const i32 d = std::abs(nearest.x - in.point.x) + std::abs(nearest.y - in.point.y);
    const auto step = [](double toward, i32 from) {
        return toward > from + 0.5 ? 1 : (toward < from - 0.5 ? -1 : 0);
    };
    e.adjusted = {nearest.x + step(cx, nearest.x), nearest.y + step(cy, nearest.y)};
    e.score = static_cast<u16>(std::min<i32>(kScoreBase + d, kScoreDisjoint - 1));
    return e;
}

}  // namespace touch_hit

void add_user32_ext_exports_touch_pointer(DllExports& exports, User32ExtManager& mgr) {
    (void)mgr;
    append_rows(exports, kTouchPointerExports);
}

}  // namespace vitreo::winapi::user32
