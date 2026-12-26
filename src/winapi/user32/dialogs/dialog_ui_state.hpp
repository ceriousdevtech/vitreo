// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dialog_ui_state.hpp
/// @brief Default processing of the UI-state messages, shared by
///        DefWindowProc and the natively hosted control procedures.

#include <vitreo/common.hpp>
#include "windowing/model/hwnd_manager.hpp"

#include <functional>

namespace vitreo::winapi::inline user32 {

using UiStateSend = std::function<u64(windowing::HWND, u32, u64, u64)>;

/// WM_CHANGEUISTATE / WM_UPDATEUISTATE / WM_QUERYUISTATE for @p hwnd; false
/// for any other message. @p send is SendMessage.
bool ui_state_message(windowing::HwndManager& hwnds, const UiStateSend& send,
                      windowing::HWND hwnd, u32 msg, u64 wParam, u64& result);

} // namespace vitreo::winapi::user32
