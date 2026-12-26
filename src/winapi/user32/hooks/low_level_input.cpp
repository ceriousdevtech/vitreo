// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// WH_KEYBOARD_LL / WH_MOUSE_LL: hardware input passes the low-level hooks
// before it reaches any message queue.
//
// Sources: Learn LowLevelKeyboardProc, LowLevelMouseProc, KBDLLHOOKSTRUCT and
// MSLLHOOKSTRUCT; everything about timing, measured on Windows 11 by
// tools/oracle_probe/lowlevel_hook_probe.c:
//  - each hook runs on the thread that installed it, which must retrieve
//    messages; GetQueueStatus or a MsgWait alone does not run it;
//  - the input waits LowLevelHooksTimeout (300 ms when unset) for the newest
//    hook. After that it goes to its window. The older hooks are not tried and
//    a late answer is ignored, although Learn describes passing the event to
//    the next hook;
//  - a call the hook thread had not begun by then never runs;
//  - a hook thread that has not retrieved messages for 5 s is skipped without
//    waiting; its hook works again once it does;
//  - CallNextHookEx waits for an older hook by the same rule, reading 0 when
//    it does not answer.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "windowing/messages/message_queue.hpp"
#include "windowing/model/hwnd_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <utility>

namespace vitreo::winapi::user32 {

namespace {

constexpr i32 kKeyboardLl = 13;  // WH_KEYBOARD_LL
constexpr i32 kMouseLl = 14;     // WH_MOUSE_LL
constexpr u32 kDefaultTimeoutMs = 300;
constexpr u32 kMaximumTimeoutMs = 1000;  // Learn: Windows 10 version 1709 and later
/// The sender id of the input stream: no guest thread, so no send ever
/// addresses it.
constexpr u32 kInputSender = 0xFFFFFFFFu;

constexpr u32 kVkShift = 0x10, kVkControl = 0x11, kVkMenu = 0x12;
constexpr u32 kVkLShift = 0xA0, kVkRShift = 0xA1, kVkLControl = 0xA2,
              kVkRControl = 0xA3, kVkLMenu = 0xA4, kVkRMenu = 0xA5;

bool is_keyboard(u32 id) {
    return id == windowing::WM::KEYDOWN || id == windowing::WM::KEYUP ||
           id == windowing::WM::SYSKEYDOWN || id == windowing::WM::SYSKEYUP;
}
bool is_mouse(u32 id) {
    return (id >= windowing::WM::MOUSEMOVE && id <= 0x020Eu) ||
           (id >= 0x00A0u && id <= 0x00ADu);
}

/// The generic key a left/right modifier belongs to; other keys unchanged.
u32 generic_key(u32 vk) {
    if (vk == kVkLShift || vk == kVkRShift) return kVkShift;
    if (vk == kVkLControl || vk == kVkRControl) return kVkControl;
    if (vk == kVkLMenu || vk == kVkRMenu) return kVkMenu;
    return vk;
}

void put(std::vector<u8>& out, u64 value, usize bytes) {
    for (usize i = 0; i < bytes; ++i) out.push_back(static_cast<u8>(value >> (8 * i)));
}

struct HookEvent {
    u32 message = 0;
    std::vector<u8> structure;
};

/// KBDLLHOOKSTRUCT {vkCode, scanCode, flags, time, dwExtraInfo}.
HookEvent keyboard_event(const windowing::MSG& msg, bool is64) {
    const u32 lp = static_cast<u32>(msg.lParam);
    const bool up = (lp & (1u << 31)) != 0;
    const u32 scan = (lp >> 16) & 0xFFu;
    bool extended = (lp & (1u << 24)) != 0;
    // The hook sees the left or right modifier, never the generic key.
    u32 vk = static_cast<u32>(msg.wParam & 0xFF);
    if (vk == kVkShift) vk = scan == 0x36 ? kVkRShift : kVkLShift;
    if (vk == kVkControl) vk = extended ? kVkRControl : kVkLControl;
    if (vk == kVkMenu) vk = extended ? kVkRMenu : kVkLMenu;
    // Right Shift is flagged extended although its scan code is not.
    if (vk == kVkRShift) extended = true;
    HookEvent event{msg.message, {}};
    bool alt = (lp & (1u << 29)) != 0;
    if (up && generic_key(vk) == kVkMenu) {
        // Alt itself going up is WM_KEYUP without LLKHF_ALTDOWN.
        event.message = windowing::WM::KEYUP;
        alt = false;
    }
    u32 flags = 0;
    if (extended) flags |= 0x01;      // LLKHF_EXTENDED
    if (msg.injected) flags |= 0x10;  // LLKHF_INJECTED
    if (alt) flags |= 0x20;           // LLKHF_ALTDOWN
    if (up) flags |= 0x80;            // LLKHF_UP
    put(event.structure, vk, 4);
    put(event.structure, scan, 4);
    put(event.structure, flags, 4);
    put(event.structure, msg.time, 4);
    put(event.structure, msg.extra_info, is64 ? 8 : 4);
    return event;
}

/// MSLLHOOKSTRUCT {pt (screen), mouseData, flags, time, dwExtraInfo}.
HookEvent mouse_event(const windowing::MSG& msg, bool is64) {
    // Non-client button messages reach the hook as their client forms.
    HookEvent event{msg.message, {}};
    if (msg.message >= 0x00A0u && msg.message <= 0x00ADu) {
        event.message = msg.message - 0x00A0u + 0x0200u;
    }
    const u32 id = event.message;
    const bool data = id == 0x020Au || id == 0x020Eu || (id >= 0x020Bu && id <= 0x020Du);
    put(event.structure, static_cast<u32>(msg.pt.x), 4);
    put(event.structure, static_cast<u32>(msg.pt.y), 4);
    put(event.structure, data ? static_cast<u32>(msg.wParam & 0xFFFF0000u) : 0u, 4);
    put(event.structure, msg.injected ? 1u : 0u, 4);  // LLMHF_INJECTED
    put(event.structure, msg.time, 4);
    if (is64) put(event.structure, 0, 4);  // alignment of the ULONG_PTR
    put(event.structure, msg.extra_info, is64 ? 8 : 4);
    return event;
}

} // namespace

void User32ExtManager::set_low_level_hooks_timeout(std::optional<u32> milliseconds) {
    m_low_level_timeout_ms.store(
        std::min(milliseconds.value_or(kDefaultTimeoutMs), kMaximumTimeoutMs));
}

void User32ExtManager::install_low_level_input_filter() {
    m_queue.set_input_filter([this](const windowing::MSG& msg, bool front) {
        return filter_low_level_input(msg, front);
    });
}

bool User32ExtManager::filter_low_level_input(const windowing::MSG& msg, bool front) {
    const u32 id = msg.message;
    const bool keyboard = is_keyboard(id);
    const bool mouse = is_mouse(id);
    if (!keyboard && !mouse) return false;
    // Input behind an event a hook still holds waits its turn, hook or not.
    if (!low_level_hooks_installed(keyboard) &&
        m_low_level_pending.load(std::memory_order_acquire) == 0) {
        // A registered hot key consumes its key-down (RegisterHotKey).
        return keyboard && dispatch_hotkey(msg);
    }
    windowing::MSG event = msg;
    if (mouse) {
        // MSLLHOOKSTRUCT.pt is in screen coordinates; the queued lParam is
        // client-relative (non-client and wheel lParams already are screen
        // coordinates).
        i32 x = static_cast<i16>(msg.lParam & 0xFFFF);
        i32 y = static_cast<i16>((msg.lParam >> 16) & 0xFFFF);
        if (id >= windowing::WM::MOUSEMOVE && id != 0x020Au && id != 0x020Eu) {
            windowing::HWND cur = msg.hwnd;
            while (cur != windowing::HWND_DESKTOP && cur != windowing::NULL_HWND) {
                const auto* w = m_hwnd_mgr.find(cur);
                if (w == nullptr) break;
                x += w->rect.left;
                y += w->rect.top;
                cur = w->parent;
            }
        }
        event.pt = {x, y};
    }
    {
        std::lock_guard lock(m_low_level_mutex);
        if (m_low_level_stop) return false;
        // A move behind an unhandled move replaces it, as in the queue itself.
        if (id == windowing::WM::MOUSEMOVE && !front && !m_low_level_input.empty() &&
            !m_low_level_input.back().front &&
            m_low_level_input.back().msg.message == id &&
            m_low_level_input.back().msg.hwnd == msg.hwnd) {
            m_low_level_input.back().msg = event;
            return true;
        }
        m_low_level_input.push_back({event, front});
        m_low_level_pending.fetch_add(1, std::memory_order_acq_rel);
        // The wait for a hook must not hold up the input source (the AppKit
        // thread, or a SendInput caller that owns the hook).
        if (!m_low_level_worker.joinable()) {
            m_low_level_worker = std::thread([this] { low_level_input_worker(); });
        }
    }
    m_low_level_cv.notify_one();
    return true;
}

void User32ExtManager::low_level_input_worker() {
    for (;;) {
        LowLevelInput input;
        {
            std::unique_lock lock(m_low_level_mutex);
            m_low_level_cv.wait(lock, [this] {
                return m_low_level_stop || !m_low_level_input.empty();
            });
            if (m_low_level_stop) return;
            input = std::move(m_low_level_input.front());
            m_low_level_input.pop_front();
        }
        const bool keyboard = is_keyboard(input.msg.message);
        if (!run_low_level_hooks(input.msg, keyboard) &&
            !(keyboard && dispatch_hotkey(input.msg))) {
            (void)m_queue.post_input_unfiltered(input.msg, input.front);
        }
        // Only now may later input bypass this thread.
        m_low_level_pending.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void User32ExtManager::stop_low_level_input() {
    {
        std::lock_guard lock(m_low_level_mutex);
        m_low_level_stop = true;
    }
    m_low_level_cv.notify_all();
    if (m_low_level_worker.joinable()) m_low_level_worker.join();
}

bool User32ExtManager::run_low_level_hooks(const windowing::MSG& msg, bool keyboard) {
    if (!low_level_hooks_installed(keyboard)) return false;
    auto chain = hook_chain(keyboard ? kKeyboardLl : kMouseLl, 0);
    if (chain.empty()) return false;
    HookEvent event = keyboard ? keyboard_event(msg, m_is_64bit)
                               : mouse_event(msg, m_is_64bit);
    if (keyboard) {
        // lParam bit 30 is the previous state; a key going up was down.
        const bool was_down = (msg.lParam & (1ull << 30)) != 0;
        m_key_in_hook.store((1u << 16) | (was_down ? 0x100u : 0u) |
                            static_cast<u32>(msg.wParam & 0xFF));
    }
    const auto answer = call_low_level_hook(kInputSender, std::move(chain), 0,
                                            event.message, std::move(event.structure));
    if (keyboard) m_key_in_hook.store(0);
    return answer.value_or(0) != 0;
}

std::optional<bool> User32ExtManager::key_state_before_hook(u32 vk) const {
    const u32 held = m_key_in_hook.load(std::memory_order_acquire);
    if (held == 0) return std::nullopt;
    const u32 key = held & 0xFFu;
    const bool same = vk == key || vk == generic_key(key) || generic_key(vk) == key;
    if (!same) return std::nullopt;
    return (held & 0x100u) != 0;
}

std::optional<u64> User32ExtManager::call_low_level_hook(
    u32 sender, std::vector<HookRegistration> chain, usize index, u64 wparam,
    std::vector<u8> structure) {
    const u32 owner = chain[index].owner_thread;
    enum : u32 { kWaiting, kRunning, kAbandoned };
    auto state = std::make_shared<std::atomic<u32>>(kWaiting);
    windowing::MessageQueue::SendWaitOptions options;
    options.timeout_ms = m_low_level_timeout_ms.load();
    options.abort_if_hung = true;
    options.hook_call = true;
    auto status = windowing::MessageQueue::SendWaitStatus::Completed;
    const u64 result = m_queue.send_to_thread(
        sender, owner,
        [this, state, chain = std::move(chain), index, wparam,
         structure = std::move(structure)]() -> u64 {
            u32 expected = kWaiting;
            if (!state->compare_exchange_strong(expected, kRunning)) return 0;
            return run_hook_at(chain, index, 0 /* HC_ACTION */, wparam, structure);
        },
        {}, options, status);
    if (status == windowing::MessageQueue::SendWaitStatus::Completed) return result;
    u32 expected = kWaiting;
    (void)state->compare_exchange_strong(expected, kAbandoned);
    return std::nullopt;
}

u64 User32ExtManager::call_next_low_level_hook(const std::vector<HookRegistration>& chain,
                                               usize index, u64 wparam, u64 lparam) {
    // The older hook gets the structure as the newer one passes it on.
    const bool keyboard = chain[index].id_hook == kKeyboardLl;
    std::vector<u8> structure(keyboard ? (m_is_64bit ? 24u : 20u)
                                       : (m_is_64bit ? 32u : 24u));
    for (usize i = 0; i < structure.size(); ++i) {
        const auto byte = m_memory.read_u8(static_cast<GuestAddr>(lparam) + i);
        if (!byte.is_ok()) return 0;
        structure[i] = byte.value();
    }
    return call_low_level_hook(ThreadManager::get_current_thread_id_static(), chain,
                               index, wparam, std::move(structure))
        .value_or(0);
}

} // namespace vitreo::winapi::user32
