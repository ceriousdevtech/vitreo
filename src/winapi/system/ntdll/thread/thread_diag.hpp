#pragma once

/// @file thread_diag.hpp
/// @brief VITREO_THREAD_DIAG gate shared by thread creation and its export.

namespace vitreo::winapi::inline ntdll {

[[nodiscard]] bool thread_diag_enabled();

} // namespace vitreo::winapi::ntdll
