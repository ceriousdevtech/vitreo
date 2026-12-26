#pragma once

/// @file gui_thread.hpp
/// @brief The threads that have become GUI threads (IsGUIThread,
///        window_tasks.cpp): marked by IsGUIThread(TRUE) and by message
///        retrieval (GetMessage / PeekMessage).

#include <vitreo/common.hpp>

namespace vitreo::winapi::inline user32 {

void mark_gui_thread(u32 thread_id);
[[nodiscard]] bool gui_thread_marked(u32 thread_id);

} // namespace vitreo::winapi::user32
